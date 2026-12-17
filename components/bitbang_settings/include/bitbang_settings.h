/*
 * Settings a device declares and something else renders -- BitBang's own,
 * such as log level and identity, and the application's alongside them.
 *
 * The device sends what it has. Nothing on the other end remembers a key
 * between requests, so a firmware that adds a choice, widens a range, renames
 * a label or drops a setting entirely just sends its current declaration and
 * the renderer follows. There is no version negotiation and no migration.
 *
 * An application registers its own table and gets its own tab. This used to
 * say the opposite -- that a sketch's own parameters belonged on the sketch's
 * own page -- which asked an application to reimplement the wire format and
 * the JSON and gave it no renderer in return, while `group` already keeps the
 * tabs apart and the mechanism was public the whole time. The camera example
 * has registered its own table since the day it was written.
 *
 * Tab order is registration order, and nothing enforces more than that.
 * BitBang's own go in during init, so they come first by construction rather
 * than by anyone remembering to.
 *
 * See device-settings.md for the wire format and the reasoning.
 */
#ifndef BITBANG_SETTINGS_H
#define BITBANG_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"
#include "bitbang_access.h"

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

/*
 * What a setting looks like right now, as opposed to how it was declared.
 *
 * A declaration is static const, which is right for almost everything: a
 * brightness is -2..2 whatever else is true. Some things are not static. A
 * manual gain means nothing while automatic gain is on; a quality range narrows
 * at a larger frame size. Those used to have no expression at all, and the
 * nearest attempt -- `reload` fields on the declaration -- could not work,
 * because a fixed field cannot say "sometimes".
 *
 * This is the mutable form. `describe` fills one from the declaration, hands it
 * to `refine` if there is one, and serializes what comes back. So the wire and
 * the renderer are unchanged: the declaration was always a bag of properties
 * that the page renders without knowing a single key, and this only changes
 * where a few of those properties come from.
 *
 * Only the fields a runtime condition plausibly moves. A key, a type or a group
 * that changed would be a different setting, and export and reset would have no
 * idea which.
 */
typedef struct {
    long min, max, step;        /* INT. All zero is unbounded, as declared */
    const char *const *choices; /* ENUM, NULL-terminated */
    const char *name;
    const char *unit;
    const char *render;

    /* Editable in principle, not right now. Distinct from readonly, which is a
     * property of the declaration and renders as text -- an IP address is never
     * editable. A disabled control renders greyed with `why` beside it, so
     * someone sees that it exists and what would bring it back.
     *
     * An affordance, and only that: a write to a disabled setting is **still
     * accepted**. What disabling almost always means is "this has no effect
     * right now" -- a manual gain while automatic gain is on, whose stored value
     * is what takes effect the moment automatic is switched off. Refusing that
     * write would be refusing to store a meaningful value, and it broke reset,
     * which restores automatic gain to its default first and then cannot restore
     * the manual gain's.
     *
     * A setting that must actually refuse says so in its own setter, by
     * returning ESP_ERR_INVALID_STATE with a reason. That is one setting's rule
     * rather than a property of the mechanism. */
    bool enabled;
    const char *why;            /* why not, when !enabled */

    /* Disabled because something this started is still running -- a scan, an
     * Apply -- and will end on its own. Implies !enabled; a page shows it as
     * waiting rather than as unavailable, and checks back sooner. Without it
     * the only feedback is a greyed button for as long as a poll takes to
     * notice, and pressing it again. */
    bool busy;

    /* Gone from the page entirely. Prefer `enabled`: hiding leaves someone
     * hunting for a control that was there a moment ago, which is what the
     * camera example's hand-written panel does today. For a control that is
     * meaningless rather than merely unavailable. */
    bool visible;
} bitbang_setting_view_t;

typedef struct bitbang_setting {
    const char *key;            /* names the setting in requests; never shown */
    bitbang_setting_type_t type;
    const char *group;          /* tab label, used verbatim */

    /* Which page renders this setting. NULL, which is almost always, means the
     * settings panel. A setting that belongs beside something else names that
     * panel instead -- "console" for log level, which is a control on the log
     * it changes -- and the settings panel leaves it out. It is still an
     * ordinary setting everywhere else: written, validated, saved and exported
     * the same way. Sent as "p". */
    const char *panel;

    /* A heading within the tab, used verbatim. NULL for a row that sits under
     * no heading, which is every row today.
     *
     * One tab of 24 rows is what the camera's panel is, and it is navigable
     * because of six headings: Resolution, Image, Exposure, Gain, White balance,
     * Correction. Six tabs of two to six rows each would be a tab bar
     * describing a sensor datasheet.
     *
     * A heading appears wherever this changes from the row before, so ordering
     * is the table's own -- nothing is grouped or sorted on a page's behalf. A
     * table that alternates between two sections therefore gets the heading
     * twice, which is the table saying something odd out loud rather than the
     * renderer quietly tidying it.
     *
     * A rendering hint, like `render`: a terminal client ignores it and loses
     * nothing. Not in bitbang_setting_view_t, and so not something `refine` can
     * move -- a row changing which heading it lives under is a rearrangement of
     * the page, not a property of the setting at this moment. */
    const char *section;
    const char *name;           /* NULL: derived from key, '_' to ' ', capitalized */
    const char *unit;           /* "bytes", "hours" -- shown beside the value */
    const char *render;         /* "slider", "radio"; NULL for the type default */

    /* One sentence saying what this setting does, for a reader who does not have
     * the datasheet. NULL for anything a label already explains.
     *
     * The device is the only thing that can write it. A renderer knows no key,
     * and a server-side table of explanations keyed by key would be the first
     * thing in this system to know that "lenc" means lens correction -- which is
     * the property the whole design exists to avoid.
     *
     * Worth being sparing with. "Brightness" needs nothing; dcw, bpc, raw_gma
     * and lenc are the reason this field exists. Every hint is bytes on every
     * declaration, and more to the point it is the only field here that can lie
     * without anything noticing: min, max and choices are enforced, `why` is
     * written at the moment it is true, and this is prose about behavior, which
     * drifts from behavior. Nothing will fail when it does.
     *
     * On the declaration rather than in the view: it describes the setting, not
     * the moment, so refine does not move it. */
    const char *hint;
    const char *confirm;        /* ACTION: the question to ask first */
    const char *done;           /* ACTION: what the page says once it ran, in
                                   place of "applied". Stays up, since an action
                                   that wants words (a restart) is usually one
                                   the page is about to lose its device to */

    long min, max, step;        /* INT. All zero means unbounded */
    const char *const *choices; /* ENUM, NULL-terminated */
    int maxlen;                 /* STR */

    /* What this setting goes back to, written the way a caller would send it:
     * "12", "true", "VGA". A string because a static table cannot hold a heap
     * cJSON, and it is parsed per the declared type at reset, by the same
     * dispatch everything else goes through -- so a default that does not fit
     * its own declaration is refused like any other bad value, which is the
     * right way to find out.
     *
     * NULL does not mean there is no default. For anything writable it means
     * "whatever this reads as at startup", which registration takes down and
     * uses from then on -- see bitbang_settings_register. A table only has to
     * write a default down when it wants one *other* than the value the device
     * comes up with: a framesize the application chose rather than inherited,
     * a log level that should go back to the shipped one.
     *
     * That leaves nothing to state for a value that lives in hardware. It was
     * stated as nothing, once, and the result was a "Restore defaults" button
     * that moved two of a camera's twenty-four rows and reported success.
     *
     * A readonly setting and an ACTION still have no default, declared or
     * taken: there is nothing to write a value back through. */
    const char *defval;

    /* An ordinary setting, which a guest -- the share link -- may change: a
     * camera's brightness, a display's slideshow speed. Unmarked, a setting
     * is privileged and only the owner link changes it, so a table that never
     * thinks about access hands guests nothing (bitbang-docs
     * device-access.md). Ignored on a `config` row, which describes the
     * board and is always the owner's. */
    bool guest;

    /* Who may change it -- or run it, for an ACTION -- when it needs a bit of
     * its own rather than one of the two settings bits: BB_ACCESS_RESTART,
     * BB_ACCESS_WIFI, or one of the app's (32 and up). 0, which is almost
     * always, means `guest` decides: BB_ACCESS_SETTINGS if set,
     * BB_ACCESS_SETTINGS_ADMIN if not.
     *
     * A session that may not change a row doesn't see it at all: a control
     * that can't be moved looks broken, and the page is what this link can
     * do. Rows nobody can change -- uptime, the address -- are shown to
     * every link that reads settings. */
    uint64_t access;

    /* Who may see it at all. 0 means BB_ACCESS_SETTINGS_READ, which every
     * link has. For a row that is nobody else's business -- the share link
     * itself (BB_ACCESS_CODES), the Wi-Fi it's configured for (BB_ACCESS_WIFI).
     * A session without it gets no row, and a write to the key is answered as
     * if there were no such key. */
    uint64_t see;

    bool secret;                /* STR: shown masked; never exported */
    bool reboot;                /* takes effect after a restart */
    bool readonly;              /* not editable; ro_reason says why */
    const char *ro_reason;

    /*
     * Do not keep this value across a reboot.
     *
     * Saving is the default, because a setting that forgets is not much of a
     * setting. The camera made the case: its sensor is reprogrammed from
     * scratch by the driver every boot, so every control on its page quietly
     * reverted, and a device on a shelf loses the only settings anybody
     * bothered to change.
     *
     * Nothing needs this today. The cases that will are worth naming, since
     * each one is a value this module would otherwise be wrong about:
     *
     *  - a value whose owner already keeps it somewhere of its own, which would
     *    be written in two places and disagree with itself as soon as one of
     *    them was edited;
     *  - a secret, whose owner may well prefer to choose where it is kept
     *    rather than have it land in this module's namespace as plain text;
     *  - something meant for this session only.
     *
     * A readonly setting, an ACTION and a `live` value need not say so. The
     * first two have nothing to write a value back through, and the third is a
     * reading rather than a choice, so none of the three is ever saved.
     */
    bool no_save;

    /* This value changes with nobody writing it: uptime, free memory, an
     * address acquired by DHCP.
     *
     * A declaration carries a version that bumps on every write, so a page can
     * ask "anything new?" and usually be told no without this module building a
     * document to answer. A value that moves on its own bumps nothing, so a
     * page trusting the version would show it frozen at whatever it held when
     * the page loaded -- worse than the focus refetch that came before.
     *
     * Saying so lets a page refetch only the tabs that need it and leave the
     * rest on the cheap answer. Wrong in the harmless direction either way: an
     * unmarked live value looks stale, a marked static one costs a fetch. */
    bool live;

    /* This value describes the hardware rather than a preference: which board
     * this is, the pin its LED is on. It is set once, usually by the installer's
     * board profile, and is only right or wrong, never better or worse.
     *
     * The difference is what restoring defaults means. A preference's default is
     * a fine place to go back to; a config value's default is only what the
     * build assumed, which for an image serving several boards is wrong for
     * most of them. So a group or whole-device reset leaves these alone, and a
     * reset of the one key, which can only be asked for on purpose, still
     * resets it. Saved, exported and imported like anything else: a setup
     * copied to a board of the same kind should carry them. */
    bool config;

    /*
     * Adjust what this setting looks like right now. NULL, which is almost
     * always, means the declaration above stands as written.
     *
     * The view arrives filled from the declaration; change what a condition
     * moves and leave the rest. Three lines is the normal size:
     *
     *     static void agc_gain_refine(bitbang_setting_view_t *v)
     *     {
     *         if (agc_on()) { v->enabled = false; v->why = "AGC is on"; }
     *     }
     *
     * One hook rather than a getter per property, because one function can
     * relate properties to each other -- a frame size that both narrows a range
     * and renames a unit says so once -- and because ten more function pointers
     * in this struct would be paid for by every table that wants none of them.
     *
     * Runs while a declaration is being built, so it must be cheap and must not
     * write settings. Reading other settings' backing state is the point of it.
     */
    void (*refine)(bitbang_setting_view_t *v);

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

    /* STR: a value written but not in force yet, or NULL when nothing is
     * waiting. Sent as `pv` beside `v` when the two differ, so a page shows
     * "workshop, after Apply" without a model of its own of what is staged.
     * For settings whose writes are staged and committed together by an
     * ACTION -- Wi-Fi's network and password -- and NULL for every other. */
    const char *(*get_pending_str)(void);

} bitbang_setting_t;

/*
 * What a table's settings should be worth at startup, when nothing has been
 * saved for them yet.
 *
 * Only ever the fallback. A setting with a value in the store gets that value
 * whichever of these is chosen -- the whole point of keeping it was that it
 * outranks anything the device or the table would otherwise have said.
 *
 * So there are two questions here and they are deliberately separate: what the
 * device does on its very first boot, and what it does on every boot after
 * somebody configured it. This answers the first.
 */
typedef enum {
    /*
     * Leave everything where it is, and take what the getters report.
     *
     * Right when something else has already put the hardware in a known state
     * and this table is a window onto it. Costs nothing at startup -- no
     * setter runs -- and the risk is the mirror image: a table that declares a
     * default nobody applied describes a device that is not in that state, and
     * a page will happily report the difference as fact.
     */
    BITBANG_SETTINGS_INIT_AS_FOUND = 0,

    /*
     * Put the device into the state the table declares.
     *
     * Every setting with a declared `defval` and nothing saved is applied
     * through its own setter, so after registration the declaration and the
     * device agree by construction rather than by everyone remembering to keep
     * them in step. This is what to pick when the table is meant to be the
     * authority on how the thing comes up -- which is usually, because a table
     * that bothered to write a default down generally meant it.
     *
     * A value already equal to its default is not written, so this costs a
     * read per row and a setter call only where the two differ. It is not free
     * of consequence, though: a setter runs at startup, and some of them do
     * more than set a register -- a camera's framesize reprograms the sensor.
     * Applying a default that the hardware cannot reach from where it is (a
     * frame size larger than the buffers allocated at init) fails here and is
     * logged, which is the right place to find out.
     */
    BITBANG_SETTINGS_INIT_DEFAULTS,
} bitbang_settings_init_t;

/*
 * Register a table. The table must outlive the call -- it is kept by
 * reference, not copied, because these are static in practice and copying
 * would put a second authority on the heap. Tables register in order and
 * render in order, which is how tab order is decided.
 *
 * Three things happen here, in this order, and the order is the whole of why
 * they are in one place:
 *
 *   1. every writable setting that declared no `defval` is read once, and
 *      that reading becomes its default;
 *   2. with INIT_DEFAULTS, every setting that declared one and has nothing
 *      saved is put into it;
 *   3. every setting with a saved value gets it applied.
 *
 * Steps 2 and 3 go through the same dispatch a POST would, so a setter runs,
 * a range is checked, and the result is saved like any other write.
 *
 * Read first. So "restore defaults" means the state the device came up in, even
 * for a setting about to be set to something a person chose three reboots ago:
 * the reading is taken before that value lands. Split across two layers, that
 * ordering is a trap for every caller in turn; here it is arranged once.
 *
 * Which means: call this when the thing being configured is ready to be read
 * and written. For a camera that is after esp_camera_init, because before it
 * every getter answers for a sensor nobody has programmed.
 *
 * A setting that should not be saved says `no_save`. A saved value that no
 * longer fits its declaration -- a range narrowed by a later build, a choice
 * withdrawn -- is refused by the same check that would refuse it from a POST,
 * and logged rather than applied.
 *
 * An application's keys contain no dot: the dot is reserved for BitBang's
 * components (bitbang_settings_register_component). A key is at most 15
 * characters, NVS's limit, or it is not saved.
 */
esp_err_t bitbang_settings_register(const bitbang_setting_t *settings,
                                  size_t count,
                                  bitbang_settings_init_t init);

/*
 * Register a table of a BitBang component's settings: the same as
 * bitbang_settings_register, for keys of the form `<protocol>.<key>` --
 * `console.log_level`, `wifi.ssid`.
 *
 * The protocol keeps a component's keys apart from an application's and from
 * every other component's, and it is where the values are kept: one NVS
 * namespace per protocol, `bb_<protocol>`, holding the part after the dot. So
 * the protocol is at most 12 characters and the part after the dot at most 15,
 * or the setting is not saved.
 */
esp_err_t bitbang_settings_register_component(const bitbang_setting_t *settings,
                                            size_t count,
                                            bitbang_settings_init_t init);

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

/* Internal: called once by bitbang_start, when cfg.settings is on.
 *
 * BitBang's own rows, on the Device tab: the share link, address, network
 * and signal, signaling server, uptime, memory, Restart and the log level. */
esp_err_t bitbang_settings_register_builtins(void);

/* -- reading and writing a setting from code -- */

/*
 * Set one setting. The whole write surface, whatever the type.
 *
 * cJSON rather than a value type of our own, because it already is one: a
 * struct with a type tag and a union of exactly these cases, already linked,
 * already what the dispatch switches on, and already familiar. A superset of
 * what settings need, which is fine -- growing into an existing vocabulary
 * beats maintaining a private one that has to be explained.
 *
 * One function rather than set_int / set_bool / set_str, because choosing a
 * function is a type assertion the module cannot answer with anything better
 * than "wrong function". Here the type is data, checked against the
 * declaration, and a mismatch comes back as "expected a number" -- the same
 * answer the browser gets, which is the point. `console.log_level` is an ENUM,
 * and nothing in the name would have told a caller to reach for set_str.
 *
 * An ACTION takes no value: pass NULL and the verb runs.
 *
 * `err` receives the reason on failure and is the whole guidance a caller
 * gets, since the declaration carries no pattern to have checked first.
 * BITBANG_SETTINGS_ERR_MAX is a good size for it. Returns ESP_OK,
 * ESP_ERR_NOT_FOUND for an unknown key, ESP_ERR_NOT_SUPPORTED for a
 * read-only one, ESP_ERR_INVALID_ARG when the value does not fit its
 * declaration, or whatever the setter returned.
 *
 * Works whether or not the settings page is served: the registry is not the
 * optional part.
 */
esp_err_t bitbang_settings_set(const char *key, const cJSON *value,
                               char *err, size_t errlen);

/*
 * Set a setting that may not be declared yet.
 *
 * Declared: exactly bitbang_settings_set. Not yet: the value is stored, and the
 * setting starts from it when its table registers -- checked against the
 * declaration then, as any saved value is, and refused then if it doesn't fit.
 *
 * For values that arrive before the code that owns them has run: the web
 * installer sends a board profile (led.pin, led.active_low) while the device is
 * still provisioning, before the app has registered anything.
 *
 * `value` is a bool, a whole number or a string. Returns ESP_OK,
 * ESP_ERR_INVALID_ARG for a value or key that can't be kept (with `err` saying
 * why), ESP_FAIL when storing it failed, or what bitbang_settings_set returned.
 */
esp_err_t bitbang_settings_preset(const char *key, const cJSON *value,
                                  char *err, size_t errlen);

/*
 * The current value, in its own type. The caller owns it and frees it with
 * cJSON_Delete.
 *
 * NULL for an unknown key, and for an ACTION, which has no value.
 *
 * If you own the value you already have it in a variable and do not need
 * this. It is for reading a setting you did not declare, which is exactly
 * when you know its type least.
 */
cJSON *bitbang_settings_get(const char *key);

/*
 * Put settings back to their defaults -- declared, or read at registration.
 *
 *   (key, NULL)    that one setting
 *   (NULL, group)  every setting on that tab
 *   (NULL, NULL)   everything with a default
 *
 * Generic, so a table does not hand-roll its own reset and get it subtly
 * different from the declaration the page is rendering. The value goes
 * through the same dispatch as any other write, so the setter runs and it is
 * saved, without this knowing how either works.
 *
 * Which means a reset is kept like any other write: what the device comes up
 * with next boot is what the reset put there, and no separate "forget the
 * saved values" step is needed or offered.
 *
 * The whole-device form is what a page offers, beside export and import, which
 * have the same scope. A group or whole-device reset skips `config` settings,
 * the ones describing the hardware: going back to the build's idea of the
 * board is not restoring anything. A reset of one key resets it regardless.
 *
 * For one key: ESP_OK, ESP_ERR_NOT_FOUND if there is no such setting,
 * ESP_ERR_INVALID_STATE if it has no default at all -- readonly, or an ACTION
 * -- or whatever refused it. For a group or for everything: always ESP_OK. One
 * setting refusing is not a reason to leave the rest as they were, and the
 * refusals are logged.
 */
esp_err_t bitbang_settings_reset(const char *key, const char *group);

/*
 * Write out anything set in the last second and a half.
 *
 * Writes are batched, because a dragged slider is one setting written about
 * three times a second with a different value each time and only the value it
 * is let go on is of any interest. So a write marks the setting and a timer
 * puts it in the store shortly after the last one -- which leaves a window
 * where the newest value is in the device but not yet in flash.
 *
 * Call this before deliberately ending that window: a restart, an OTA switching
 * partitions, a power-down a device can see coming. Nobody has to call it to be
 * correct in the ordinary case, and calling it when nothing is pending costs a
 * walk over the tables.
 *
 * No status, because there is nothing a caller could do about a store that
 * would not take a value -- and a function returning a code it never varies
 * teaches people to stop reading codes. A failure is logged by the store,
 * against the key it happened to.
 */
void bitbang_settings_flush(void);

/*
 * Say, from inside a setter, that other settings changed with this one.
 *
 * The reply then tells the page to re-read: a group name re-reads that tab,
 * NULL re-reads the whole declaration, which is also what you want when a
 * setting moved between tabs or a tab appeared.
 *
 * A call rather than a field on the declaration, because only the setter
 * knows. This was `reload` and `reload_group`, which could not work as
 * documented -- their comment said "set by a setter", but every table is
 * static const, so they were a fixed property that fired on every write.
 * A framesize that narrows another setting's range at one resolution and
 * narrows nothing at another had to declare the reload unconditionally.
 *
 * Worth knowing what this is worth: the page already re-reads everything
 * when the window regains focus, and a full fetch is always correct. This
 * makes the refresh immediate for someone watching a tab while a sibling
 * changes under them. It is an optimization on that, not the mechanism
 * holding the page together -- which is also why two settings writes running
 * at once may attribute one invalidation to the other. The cost is a
 * spurious refetch or a missed one, and the focus refetch covers both.
 */
void bitbang_settings_invalidate(const char *group);

/*
 * Say that settings changed with no write going through here -- a change that
 * finishes after the request that started it has been answered.
 *
 * Moves the version a page polls, so its next `?rev=` sees something new. Wi-Fi
 * is the case it exists for: Apply answers at once, before switching networks,
 * and the outcome -- committed, or rolled back with a reason -- lands seconds
 * later in a task of its own. Without this, a page polling by revision would
 * keep showing the staged value as pending after it had been committed.
 */
void bitbang_settings_touch(void);

/* -- carrying settings off the device and back -- */

/*
 * Every setting's current value, as a flat JSON object. The caller owns it
 * and frees it with cJSON_Delete.
 *
 *   { "framesize": "VGA", "quality": 12, "hflip": false }
 *
 * Values only, never the declaration: the declaration belongs to the
 * firmware and a stale copy would fight it on restore. Each value keeps its
 * own type, which is what makes an export exactly what import feeds back.
 *
 * cJSON rather than serialized text, because a caller that wants text calls
 * cJSON_Print, while one that wants to merge two documents, drop a group or
 * embed settings in a larger backup would have to parse the text straight
 * back. Serializing belongs to whoever is writing a file.
 *
 * Readonly values are in, even though import cannot use them, because an
 * export is a record as much as a restore point: the URL and the firmware
 * are the context that makes the writable half worth reading later. Import
 * expects them and does not count them as skipped.
 *
 * Out: actions, which have no value to record; `live` values, which are a
 * reading of the moment rather than setup; `no_save` ones, which their owner
 * keeps -- and between those two, nothing about Wi-Fi, so one file serves
 * boards on any network; and **secrets, always**. An
 * export cannot fully restore one, so those have to be re-entered. That is a
 * stated limitation rather
 * than something to paper over with a flag -- an include_secrets option is how
 * a credential ends up in a backup file.
 */
cJSON *bitbang_settings_export(void);

/*
 * Apply a document from export. Never fails wholesale.
 *
 * Atomicity is not available: a setter touches hardware, so a key that
 * refuses partway through cannot be rolled back. Import applies what it can
 * and reports the rest, with `applied` and `skipped` counts if you want them
 * (either may be NULL). Skipped covers keys that are unknown here, readonly,
 * or refused -- a range that narrowed between firmwares makes a once-valid
 * value invalid, which is information rather than a reason to discard the
 * document.
 *
 * Applied in declaration order rather than document order, so a table author
 * controls the sequence where one setting affects what another accepts.
 *
 * Actions are skipped explicitly rather than by absence. An export carries
 * none, since a verb has no value -- but a hand-edited or hostile document
 * can name one, and an import that ran a factory reset because it appeared
 * as a key would be indefensible.
 *
 * "Reset, then import" is the way to a deterministic state, since a key the
 * document does not mention is left as it was.
 */
esp_err_t bitbang_settings_import(const cJSON *doc, int *applied, int *skipped);

/* -- the HTTP door onto the same dispatch -- */

/* Internal: called by bitbang_httpd for the settings page. A sketch does not
 * call this.
 *
 * Answer a request. `query` is what followed '?', or NULL. `body` is the
 * request body for POST. On return *status is the HTTP status and the value
 * is a malloc'd JSON document the caller frees; NULL means out of memory.
 *
 * Every declaration carries "rev", a version that bumps on each successful write,
 * and a caller that already has one can say so:
 *
 *     GET  (no query)      {"rev":47,"settings":[...]}
 *     GET  ?rev=47         {"rev":47}                   nothing changed
 *     GET  ?rev=47         {"rev":48,"settings":[...]}  something did
 *     GET  ?g=Camera       that tab, with the same global "rev"
 *     POST a write         {"k":...,"v":...,"rev":48}   "v" is the value, "rev" the version
 *
 * So "rev" is always present and "settings" only when it is worth sending. A
 * poller checks for the settings key and does nothing when it is absent, which
 * is most of the time.
 *
 * Deliberately not ETag and If-None-Match. That is the idiomatic spelling of
 * exactly this and it buys nothing here: the request travels browser, service
 * worker, data channel, device, with no cache between the ends that would
 * understand a 304. It would cost this function the ability to see and return
 * headers, which it has not got, and an empty-bodied 304 would be a new case
 * for the SWSP response path. A ten-byte body against two mechanisms.
 *
 * The version says nothing about a setting whose value moves on its own -- see
 * `live` on the declaration.
 *
 * `access` is the asking session's mask (bitbang_access.h). It decides which
 * rows the declaration holds (`guest`, `access` and `see` on each), which
 * writes are taken, and whether ?reset (BB_ACCESS_SETTINGS_ADMIN, and only
 * the rows the session may change), ?export and ?import (BB_ACCESS_BACKUP)
 * are. */
char *bitbang_settings_handle(const char *method, const char *query,
                            const char *body, size_t body_len,
                            uint64_t access, int *status);

/* Internal: the one query-string reader for bitBang's own paths, here and in
 * bitbang_httpd.
 *
 * True when `query` (what followed '?', or NULL) has a parameter called
 * `name`, matched on the whole name: "g" is not found in "tag=1", and every
 * parameter is looked at, so "tag=1&g=Camera" finds g. *val points at its
 * value, still percent-encoded and not terminated, and *len is its length, 0
 * for a bare flag such as "reset". Either may be NULL. The first of several
 * wins. */
bool bitbang_query_param(const char *query, const char *name,
                         const char **val, size_t *len);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_SETTINGS_H */
