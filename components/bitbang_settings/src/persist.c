/*
 * What a setting is worth between boots.
 *
 * Saving is on for every writable setting unless its table says `no_save`.
 *
 * It was the owner's job until a camera demonstrated what that costs. Its
 * twenty-four controls live in sensor registers that the driver reprograms from
 * scratch on every boot, so everything anyone set was gone at the next power
 * cycle -- and the fix, written in the example, was a hundred and twenty lines
 * that the next device to have settings would have copied. That is the
 * duplication this component exists to remove, and there was nothing device-
 * specific in any of it: after a successful write, keep the value; at
 * registration, put it back.
 *
 * What is genuinely the owner's is *whether*, which is one field.
 *
 * Values are kept as text rather than through NVS's typed setters, because text
 * is already the currency here: `defval` is text, so one formatter and one
 * parser serve declared defaults, defaults read at startup and saved values
 * alike, and a value restored from flash is checked by exactly the code that
 * checks a POST.
 *
 * Its own file since it stopped being small. It shares no state with the
 * registry -- it keeps its own list of the tables it was handed -- and talks to
 * it through the eight functions in settings_private.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

#include "settings_private.h"
#include "settings_store.h"

static const char *TAG = "bb_persist";

/* The store decides this, because it is the one number both halves of the
 * storage have to agree about. See settings_store.h. */
#define VALUE_MAX BB_STORE_VALUE_MAX

/* Matches the registry's own limit, and for the same reason: BitBang's own
 * table, the console's, and whatever the application adds. */
#define MAX_TABLES 8

/* What this file knows about one row that its table does not say.
 *
 * Both fields are about the same row and are wanted by the same rows, so they
 * are one array and one allocation. They were two, with two lazy allocations
 * under two different conditions and two out-of-memory messages, which is three
 * more things to keep in step than the job needs. */
typedef struct {
    /* What the setting read as at registration, for one that declared no
     * default of its own. Empty means it has no default either way. */
    char boot[VALUE_MAX];
    /* Written since the last flush. */
    bool dirty;
} row_state_t;

/* The tables handed over at registration. Its own list rather than a window
 * into the registry's: the two halves then share no state at all, and this one
 * holds exactly what it needs to. */
static struct {
    const bitbang_setting_t *settings;
    size_t count;
    row_state_t *rows;          /* count of them, or NULL if none was needed */
} s_tables[MAX_TABLES];
static size_t s_table_count;

/*
 * Which row of which table a setting is, by where it sits in memory.
 *
 * Tables are held by reference and are const to everyone here, so anything
 * remembered per setting lives beside the table and is found by the pointer's
 * offset into it. That arithmetic was written out twice, once for defaults and
 * once for saving, with a different tail glued on each time.
 *
 * NULL for a setting from no table this file was given, which is not something
 * a caller can arrange but is worth being honest about.
 */
static row_state_t *row_of(const bitbang_setting_t *s)
{
    if (s == NULL) {
        return NULL;
    }
    for (size_t t = 0; t < s_table_count; t++) {
        const bitbang_setting_t *base = s_tables[t].settings;
        if (s >= base && s < base + s_tables[t].count) {
            return s_tables[t].rows ? &s_tables[t].rows[s - base] : NULL;
        }
    }
    return NULL;
}

const char *bb_persist_default(const bitbang_setting_t *s)
{
    const row_state_t *row = row_of(s);
    return (row != NULL && row->boot[0] != '\0') ? row->boot : NULL;
}

static void flush_dirty(void);

/* A setting is saved if a value can be written back through it and the value
 * means something later. The three exclusions are not preferences:
 *
 *   no setter   nothing to restore through, whatever the table says
 *   ACTION      a verb, with no value to keep
 *   live        uptime, free memory, an address from DHCP. Saving a reading and
 *               replaying it next boot would state something false as a fact
 *               about the device, and nothing would correct it until the value
 *               moved on its own.
 */
static bool saveable(const bitbang_setting_t *s)
{
    /* writable() rather than a second look at the setters, which is how this
     * was written and how it went wrong: that copy checked the setter and not
     * `readonly`, so a row declared readonly with a setter still present would
     * have been saved and replayed into the device at boot -- past the one
     * word the table used to say it should not be written. No table does that
     * today. Asking the function whose job this is means none can. */
    if (s->no_save || s->live || !bb_setting_writable(s)) {
        return false;
    }
    /* And readable, because a value that cannot be read cannot be kept. */
    switch (s->type) {
    case BITBANG_SETTING_BOOL: return s->get_bool != NULL;
    case BITBANG_SETTING_INT:  return s->get_int  != NULL;
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR:  return s->get_str  != NULL;
    case BITBANG_SETTING_ACTION:
    default:                   return false;   /* a verb has no value */
    }
}

/* A setting's current value as the text a caller would have sent. False when
 * there is nothing to read it with, or when the value will not fit -- and a
 * value that will not fit is never truncated, because a truncated value is one
 * the setting would refuse and the refusal would say nothing about why. */
static bool value_text(const bitbang_setting_t *s, char *buf, size_t n)
{
    int len = -1;

    switch (s->type) {
    case BITBANG_SETTING_BOOL:
        if (s->get_bool != NULL) {
            len = snprintf(buf, n, "%s", s->get_bool() ? "true" : "false");
        }
        break;
    case BITBANG_SETTING_INT:
        if (s->get_int != NULL) {
            len = snprintf(buf, n, "%ld", s->get_int());
        }
        break;
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR:
        if (s->get_str != NULL) {
            const char *v = s->get_str();
            len = snprintf(buf, n, "%s", v ? v : "");
        }
        break;
    case BITBANG_SETTING_ACTION:
    default:
        break;
    }
    return len >= 0 && len < (int) n;
}

bool bb_store_locate(const char *key, char ns[BB_STORE_KEY_MAX],
                     const char **nvs_key)
{
    const char *dot = strchr(key, '.');

    if (dot == NULL) {
        if (strlen(key) >= BB_STORE_KEY_MAX) {
            return false;
        }
        snprintf(ns, BB_STORE_KEY_MAX, "%s", BB_STORE_APP_NAMESPACE);
        *nvs_key = key;
        return true;
    }

    size_t plen = (size_t) (dot - key);
    const char *rest = dot + 1;
    if (plen == 0 || plen > BB_STORE_PREFIX_MAX ||
        rest[0] == '\0' || strlen(rest) >= BB_STORE_KEY_MAX ||
        strchr(rest, '.') != NULL) {
        return false;
    }
    /* "bb_settings" is where keys without a dot go, so a protocol by that name
     * would share a namespace with the application and could collide with it.
     * Moot once application settings move to a namespace per project, and
     * refused until then. */
    if (plen == strlen("settings") && strncmp(key, "settings", plen) == 0) {
        return false;
    }
    snprintf(ns, BB_STORE_KEY_MAX, "bb_%.*s", (int) plen, key);
    *nvs_key = rest;
    return true;
}

/* The key in the store is the setting's own, which is what lets a later build
 * reorder or rename around it and still find the value. The limits are NVS's,
 * on both halves of a dotted key; the longest in the tables that exist is
 * "special_effect" at fourteen of a possible fifteen, close enough to check
 * rather than assume, because one character more would fail every save for
 * that setting with nothing but a false to explain it. */
static bool key_fits(const bitbang_setting_t *s)
{
    char ns[BB_STORE_KEY_MAX];
    const char *name;

    if (bb_store_locate(s->key, ns, &name)) {
        return true;
    }
    ESP_LOGE(TAG, "%s: no place to keep it -- a key is at most %d characters, "
                  "or <protocol>.<key> with a protocol of at most %d", s->key,
             BB_STORE_KEY_MAX - 1, BB_STORE_PREFIX_MAX);
    return false;
}

/* One setting, to the store, now. */
static void write_through(const bitbang_setting_t *s)
{
    char text[VALUE_MAX];

    if (!saveable(s) || !key_fits(s)) {
        return;
    }
    if (!value_text(s, text, sizeof(text))) {
        ESP_LOGW(TAG, "%s: value too long to keep (max %d)", s->key,
                 VALUE_MAX - 1);
        return;
    }
    /* Not checked, and not because failing is fine: the store logs it, where it
     * knows what went wrong. A device that cannot write flash should go on
     * serving the settings it has rather than start refusing writes. */
    bb_store_put(s->key, text);
}

/*
 * Everything written since the last time, in one pass.
 *
 * Under the lock, because it reads values through the same getters a write
 * uses. Cheap when nothing is dirty, which is nearly always.
 */
static void flush_dirty(void)
{
    int n = 0;

    bb_settings_lock();
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; s_tables[t].rows != NULL && i < s_tables[t].count; i++) {
            if (!s_tables[t].rows[i].dirty) {
                continue;
            }
            /* Cleared before the write, not after. A value written while this
             * one is going out should mark the setting again rather than be
             * swallowed by a flag this loop was about to clear. */
            s_tables[t].rows[i].dirty = false;
            write_through(&s_tables[t].settings[i]);
            n++;
        }
    }
    bb_settings_unlock();

    if (n > 0) {
        ESP_LOGD(TAG, "%d setting%s written", n, n == 1 ? "" : "s");
    }
}

/*
 * Mark it, and push the deadline out.
 *
 * A dragged slider is one setting written about three times a second for as
 * long as the drag lasts, each time with a different value -- so NVS's own
 * "same value, skip it" does nothing here and every one of them would be a
 * flash write. Ten of them for one adjustment of one control, and the nine that
 * were passed through on the way are of no interest to anybody.
 *
 * Restarting the timer on each write rather than letting the first one run is
 * what makes it one write per adjustment instead of one per interval. Costs the
 * last value being unsaved for SAVE_AFTER_MS, which a power cut inside that
 * window would lose. A second and a half against a flash erase every 300 ms is
 * the trade, and anything that must not lose it can say so by calling
 * bitbang_settings_flush.
 *
 * Failing to arm the timer writes immediately instead. Losing the coalescing is
 * a cost; losing the setting is a defect.
 */
#define SAVE_AFTER_MS 1500

void bb_persist_on_write(const bitbang_setting_t *s)
{
    row_state_t *row = row_of(s);

    if (!saveable(s)) {
        return;
    }
    /* Nowhere to mark it, or no clock to come back on: write it now and lose
     * the batching, which is a cost, rather than the value, which would be a
     * defect. */
    if (row == NULL) {
        write_through(s);
        return;
    }
    row->dirty = true;
    if (!bb_store_defer(flush_dirty, SAVE_AFTER_MS)) {
        row->dirty = false;
        write_through(s);
    }
}

void bitbang_settings_flush(void)
{
    /* A deferred callback still outstanding is left alone: it will find nothing
     * marked and do nothing, which is cheaper than an interface for cancelling
     * it and one less thing for a store to have to implement. */
    flush_dirty();
}

/*
 * Take the defaults, then put back what was saved. In that order.
 *
 * The order is the reason these are one function and not two. A setting with no
 * declared default takes the value it reads as now, and "now" has to mean
 * before any saved value is applied -- otherwise a device that has been
 * configured once has that configuration as its own default, "restore
 * defaults" restores it, and there is no way back to how the thing arrived.
 * Read first and the default is the factory state for the life of the device,
 * however many times it is set and rebooted.
 */
/* Room for what this module remembers per row, if any row wants it.
 *
 * One allocation for the whole table, on the first row that needs it, so a
 * table of readonly values costs nothing and a table of twenty-four costs one
 * calloc. Absent is handled everywhere rather than fatal: without it a setting
 * has no read default and its writes go to the store one at a time, which is a
 * degraded device rather than a broken one. */
static void make_room(size_t index)
{
    const size_t count = s_tables[index].count;

    for (size_t i = 0; i < count; i++) {
        if (!saveable(&s_tables[index].settings[i])) {
            continue;
        }
        s_tables[index].rows = calloc(count, sizeof(row_state_t));
        if (s_tables[index].rows == NULL) {
            ESP_LOGW(TAG, "no memory for %u rows of settings state; this "
                          "table keeps only the defaults it declared and "
                          "writes one at a time", (unsigned) count);
        }
        return;
    }
}

/* Step 1: what the device came up as, for every row that declared no default.
 *
 * A declared default outranks a read one, because it was a decision rather than
 * an observation: an application that chose VGA wants VGA back, not whatever
 * the sensor happened to be holding when it was asked.
 *
 * The saveable() test is the same one saving uses, deliberately: a value worth
 * keeping across a reboot is a value worth being able to return to, and one
 * that is not -- a reading, a readonly address -- is neither. */
static int take_defaults(size_t index)
{
    int taken = 0;

    for (size_t i = 0; i < s_tables[index].count; i++) {
        const bitbang_setting_t *s = &s_tables[index].settings[i];
        row_state_t *row = s_tables[index].rows ? &s_tables[index].rows[i] : NULL;

        if (row == NULL || s->defval != NULL || !saveable(s)) {
            continue;
        }
        if (!value_text(s, row->boot, sizeof(row->boot))) {
            continue;
        }
        taken++;
    }
    return taken;
}

/* Steps 2 and 3: what somebody set, or failing that what the table declares.
 *
 * One pass, because the two are one decision per row with an order to it, and
 * two passes would apply a default and then immediately overwrite it -- a
 * setter call, and for something like a framesize a sensor reprogram, to reach
 * a state nothing was ever going to stay in. */
static void apply_wanted(size_t index, bitbang_settings_init_t init,
                         int *restored, int *applied, int *refused)
{
    for (size_t i = 0; i < s_tables[index].count; i++) {
        const bitbang_setting_t *s = &s_tables[index].settings[i];
        char saved[VALUE_MAX], now[VALUE_MAX] = "";
        const char *wanted = NULL;
        bool from_store = false;

        if (!saveable(s) || !key_fits(s)) {
            continue;
        }

        if (bb_store_get(s->key, saved, sizeof(saved))) {
            /* A saved value outranks everything, under either mode: somebody
             * chose it on this device, which beats what the table says a fresh
             * one ought to look like. */
            wanted = saved;
            from_store = true;
        } else if (init == BITBANG_SETTINGS_INIT_DEFAULTS) {
            /* Nothing saved -- a first boot, or a factory-erased one. The
             * declared default only: a read one is by definition already the
             * value, so applying it would be a setter call to change nothing. */
            wanted = s->defval;
        }
        if (wanted == NULL) {
            continue;
        }

        /* Already there, so leave it alone. This is what makes INIT_DEFAULTS
         * cost a comparison per row rather than a setter call per row, and it
         * matters beyond the cost: a camera's framesize setter reprograms the
         * sensor, and doing that on every boot to arrive where the sensor
         * already was would be a worse first frame for nothing. */
        if (value_text(s, now, sizeof(now)) && strcmp(now, wanted) == 0) {
            continue;
        }

        cJSON *v = bb_setting_text_as_value(s, wanted);
        if (v == NULL) {
            continue;
        }
        /* Through the front door, so it gets the range check, the choice check
         * and the setter a POST would get. A build that has since narrowed a
         * range or withdrawn a choice refuses the old value here and names it,
         * instead of letting it in by a side entrance no declaration governs.
         * A declared default that does not fit its own declaration is caught
         * the same way, on the first boot rather than whenever somebody
         * presses reset. */
        char err_msg[BITBANG_SETTINGS_ERR_MAX] = "";
        if (bb_setting_apply(s, v, err_msg, sizeof(err_msg)) == ESP_OK) {
            ++*(from_store ? restored : applied);
            /* Named, not only counted. "1 restored" said something was put
             * back but not what, and a camera that came up at the wrong size
             * could not be explained from the log because of it. */
            ESP_LOGI(TAG, "%s: %s %s (was %s)", s->key,
                     from_store ? "restored" : "default", wanted, now[0] ? now : "unreadable");
        } else {
            ++*refused;
            ESP_LOGW(TAG, "%s: %s value \"%s\" refused: %s", s->key,
                     from_store ? "saved" : "default", wanted,
                     err_msg[0] ? err_msg : "no reason given");
        }
        cJSON_Delete(v);
    }
}

void bb_persist_adopt(const bitbang_setting_t *settings, size_t count,
                      bitbang_settings_init_t init)
{
    int restored = 0, applied = 0, refused = 0;

    if (s_table_count >= MAX_TABLES) {
        ESP_LOGE(TAG, "no room to keep another table's settings");
        return;
    }
    const size_t index = s_table_count++;
    s_tables[index].settings = settings;
    s_tables[index].count = count;
    s_tables[index].rows = NULL;

    make_room(index);
    const int taken = take_defaults(index);
    apply_wanted(index, init, &restored, &applied, &refused);

    ESP_LOGI(TAG, "%d defaults read, %d restored, %d set to a default%s", taken,
             restored, applied, refused ? " (some refused, above)" : "");
}
