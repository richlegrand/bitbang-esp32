#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "bitbang_settings.h"
#include "settings_private.h"
#include "settings_store.h"

static const char *TAG = "bb_settings";

/* Tables are kept by reference, so this is a list of tables rather than one
 * flat array. Eight is well past what a device has: BitBang's own, the
 * console's, and whatever the application adds. */
#define MAX_TABLES 8

static struct {
    const bitbang_setting_t *settings;
    size_t count;
} s_tables[MAX_TABLES];
static size_t s_table_count;

/* Defined below registration, which is near the top because it is what a
 * reader looks for first. */
static const bitbang_setting_t *find(const char *key);

/* What a setter asked to have re-read, belonging to the write in progress.
 *
 * Cleared before the setter runs and read after it, so an invalidation is
 * attributed to the write that caused it. A single pair rather than
 * something per-caller: two writes running at once on different workers
 * could cross. The cost is a spurious refetch or a missed one, and the page
 * re-reads everything on focus regardless -- see bitbang_settings_invalidate
 * in the header. */
static const char *s_invalidate_group;
static bool        s_invalidate_asked;

/* Bumped on every write that succeeds, so a page can ask "has anything
 * changed?" without this building a declaration to answer.
 *
 * Worth a counter because the answer is almost always no. A page polls while it
 * is visible, the camera's declaration is 2.1 KB, and calling every getter to
 * produce it several times a minute for each viewer -- on a link where the
 * console already contends with video -- buys nothing on the polls where
 * nothing moved.
 *
 * Compared for difference, never for order, so wrapping is harmless.
 *
 * A hash of the declaration would be the other way to answer, and it is worse:
 * hashing means building the document, which is the work being avoided.
 *
 * What a counter cannot cover is a value that moves with nobody writing it --
 * uptime, free memory, an address. Nothing bumps for those, which is what the
 * `live` flag is for: a page refetches those groups itself rather than
 * believing this. */
static uint32_t s_version;

/* Serializes writes against each other and against building a declaration.
 *
 * Not needed while every property was static: a value read a moment stale is
 * harmless, and the page refetches. A refine hook changes that, because it
 * reads other settings' state -- so a document built across a write can say agc
 * is off in one row and, three rows later, that agc_gain is disabled because agc
 * is on. Neither row is wrong; the pair describes a state the device was never
 * in, and a page rendering it looks broken with nothing to blame.
 *
 * Recursive, because a setter calling bitbang_settings_set is a reasonable thing
 * to write -- one setting adjusting another is the case refine exists for -- and
 * deadlocking it would be a bad way to find out.
 *
 * Created on the first register, which happens during init before anything can
 * ask. NULL means nothing has registered, so there is nothing to protect. */
static SemaphoreHandle_t s_lock;

static inline void lock(void)   { if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static inline void unlock(void) { if (s_lock) xSemaphoreGiveRecursive(s_lock); }

/* The same pair as plain functions, because persist.c holds this across a
 * flush and an inline one does not cross a translation unit. Wrappers rather
 * than a rename, so the eight call sites in here stay as short as what they
 * are doing deserves. */
void bb_settings_lock(void)   { lock(); }
void bb_settings_unlock(void) { unlock(); }

void bitbang_settings_invalidate(const char *group)
{
    s_invalidate_group = group;
    s_invalidate_asked = true;
}

void bitbang_settings_touch(void)
{
    /* Before any table registers there is no lock and nothing to describe. */
    if (s_lock == NULL) {
        return;
    }
    lock();
    s_version++;
    unlock();
}

static esp_err_t register_table(const bitbang_setting_t *settings, size_t count,
                                bitbang_settings_init_t init, bool component)
{
    if (settings == NULL || count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_table_count >= MAX_TABLES) {
        ESP_LOGE(TAG, "no room for another settings table");
        return ESP_ERR_NO_MEM;
    }
    /* Here rather than in an init call, because registration is the first thing
     * that happens and there is no init call to put it in. Single-threaded at
     * this point -- registration runs before the bridge is serving. */
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateRecursiveMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* Before the table is visible, so a duplicate is reported against the
     * table that brought it rather than found later by whichever lookup got
     * there first. Two settings under one key were always ambiguous -- find()
     * returns the earlier and the later one is unreachable -- and saving makes
     * it worse, because they would share a slot in NVS and overwrite each
     * other. Reported and left alone: refusing the whole table over one key
     * would take a device's entire page away. */
    for (size_t i = 0; i < count; i++) {
        if (find(settings[i].key) != NULL) {
            ESP_LOGE(TAG, "%s: already declared by another table; "
                          "the earlier one wins and this one is unreachable",
                     settings[i].key);
        }
        /* The dot is what keeps the two kinds of key apart: an application's
         * setting called `enabled` must not meet a component's the day that
         * component ships. Reported and left alone, for the same reason as a
         * duplicate. */
        bool dotted = strchr(settings[i].key, '.') != NULL;
        if (dotted && !component) {
            ESP_LOGE(TAG, "%s: a dot is reserved for bitBang's components, "
                          "whose keys are <protocol>.<key>; rename it",
                     settings[i].key);
        } else if (!dotted && component) {
            ESP_LOGE(TAG, "%s: a component's keys are <protocol>.<key>",
                     settings[i].key);
        }
    }

    s_tables[s_table_count].settings = settings;
    s_tables[s_table_count].count = count;
    s_table_count++;

    /* Read the defaults, then apply -- the declared ones if this table asked
     * for them, the saved ones always. All of it in one place and in that
     * order; see bb_persist_adopt, and the note on this function in the
     * header. */
    bb_persist_adopt(settings, count, init);
    return ESP_OK;
}

esp_err_t bitbang_settings_register(const bitbang_setting_t *settings,
                                  size_t count,
                                  bitbang_settings_init_t init)
{
    return register_table(settings, count, init, false);
}

esp_err_t bitbang_settings_register_component(const bitbang_setting_t *settings,
                                            size_t count,
                                            bitbang_settings_init_t init)
{
    return register_table(settings, count, init, true);
}

static const bitbang_setting_t *find(const char *key)
{
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            if (strcmp(s_tables[t].settings[i].key, key) == 0) {
                return &s_tables[t].settings[i];
            }
        }
    }
    return NULL;
}

/*
 * A setting's default: what its table declared, or failing that what it read as
 * when its table was registered.
 *
 * Everything that asks about a default goes through here rather than reading
 * `defval`, because from outside this module the two are the same thing. A page
 * shows one, reset applies one, and neither has any business knowing that a
 * camera's twenty-two came off the sensor at boot while its framesize was
 * written down by hand.
 *
 * The table is const to us -- it is somebody's static array -- so the taken
 * ones live beside it rather than in it, and the index comes from the pointer's
 * offset into the table it belongs to.
 */
static const char *default_of(const bitbang_setting_t *s)
{
    if (s == NULL) {
        return NULL;
    }
    if (s->defval != NULL) {
        return s->defval;
    }
    /* Nothing declared, so whatever it read as when its table registered --
     * which persist.c took down and is the only thing that remembers. From
     * here on out the two are the same thing: a page shows one, reset applies
     * one, and neither has any business knowing which kind it got. */
    return bb_persist_default(s);
}

/* -- the declaration -- */

bool bb_setting_writable(const bitbang_setting_t *s)
{
    if (s->readonly) {
        return false;
    }
    switch (s->type) {
    case BITBANG_SETTING_BOOL:   return s->set_bool != NULL;
    case BITBANG_SETTING_INT:    return s->set_int  != NULL;
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR:    return s->set_str  != NULL;
    case BITBANG_SETTING_ACTION: return s->run      != NULL;
    }
    return false;
}

static const char *type_name(bitbang_setting_type_t t)
{
    switch (t) {
    case BITBANG_SETTING_BOOL:   return "bool";
    case BITBANG_SETTING_INT:    return "int";
    case BITBANG_SETTING_ENUM:   return "enum";
    case BITBANG_SETTING_STR:    return "str";
    case BITBANG_SETTING_ACTION: return "action";
    }
    return "str";
}

/* One entry. Only what this setting actually has: a renderer needs every
 * value it uses to be here, and nothing it does not use costs bytes. */
/* The declaration's renderable half, as a thing a refine hook can adjust.
 *
 * Enabled and visible default true, and nothing in the declaration can say
 * otherwise -- a setting that is never editable declares `readonly`, which is a
 * different answer rendered differently. These two exist only for a condition
 * to turn off. */
static bitbang_setting_view_t view_of(const bitbang_setting_t *s)
{
    return (bitbang_setting_view_t){
        .min = s->min, .max = s->max, .step = s->step,
        .choices = s->choices,
        .name = s->name, .unit = s->unit, .render = s->render,
        .enabled = true, .why = NULL, .visible = true,
    };
}

/* -- who may (bitbang-docs device-access.md) -- */

static uint64_t access_of(const bitbang_setting_t *s)
{
    if (s->access) {
        return s->access;
    }
    return s->guest && !s->config ? BB_ACCESS_SETTINGS : BB_ACCESS_SETTINGS_ADMIN;
}

static uint64_t see_of(const bitbang_setting_t *s)
{
    return s->see ? s->see : BB_ACCESS_SETTINGS_READ;
}

/* Whether a session holding `mask` gets this row in its declaration: not a
 * row behind a bit it lacks, and not one it may not change. A control that
 * can't be moved looks broken, and the page is what this link can do. A row
 * nobody changes -- uptime, the address -- is information, and shown. */
static bool row_shown(const bitbang_setting_t *s, uint64_t mask)
{
    if (!bb_access_has(mask, see_of(s))) {
        return false;
    }
    return !bb_setting_writable(s) || bb_access_has(mask, access_of(s));
}

static cJSON *describe(const bitbang_setting_t *s)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return NULL;
    }

    /* Everything below reads the view, not the declaration, so a hook that
     * moves a range or a label is honored by one code path rather than by each
     * place a property is serialized. */
    bitbang_setting_view_t v = view_of(s);
    if (s->refine != NULL) {
        s->refine(&v);
    }

    cJSON_AddStringToObject(o, "k", s->key);
    cJSON_AddStringToObject(o, "t", type_name(s->type));
    if (s->group != NULL)  cJSON_AddStringToObject(o, "g", s->group);
    if (s->panel != NULL)  cJSON_AddStringToObject(o, "p", s->panel);
    /* Declaration, not view: a heading is where a row lives, not what is true
     * about it now. */
    if (s->section != NULL) cJSON_AddStringToObject(o, "sec", s->section);
    if (v.name   != NULL)  cJSON_AddStringToObject(o, "n", v.name);
    if (v.unit   != NULL)  cJSON_AddStringToObject(o, "u", v.unit);
    if (v.render != NULL)  cJSON_AddStringToObject(o, "r", v.render);
    /* Declaration, not view: what a setting does does not change with the
       moment. */
    if (s->hint != NULL)   cJSON_AddStringToObject(o, "hint", s->hint);
    /* Off only when a hook said so, so the common declaration sends neither and
     * a page reading no key gets the right default. */
    if (!v.enabled || v.busy) {
        cJSON_AddBoolToObject(o, "en", false);
        if (v.why != NULL) cJSON_AddStringToObject(o, "why", v.why);
        if (v.busy) cJSON_AddBoolToObject(o, "busy", true);
    }
    if (!v.visible) cJSON_AddBoolToObject(o, "hide", true);
    /* Sent as the declared text rather than a typed value: the page shows it
     * and may offer a revert, and both want the same string the table wrote.
     * Absent when there is no default, which is how a page knows not to
     * offer one. */
    const char *dflt = default_of(s);
    if (dflt != NULL) cJSON_AddStringToObject(o, "d", dflt);

    switch (s->type) {
    case BITBANG_SETTING_BOOL:
        if (s->get_bool) cJSON_AddBoolToObject(o, "v", s->get_bool());
        break;
    case BITBANG_SETTING_INT:
        if (s->get_int) cJSON_AddNumberToObject(o, "v", (double) s->get_int());
        if (v.min != v.max) {
            cJSON_AddNumberToObject(o, "min", (double) v.min);
            cJSON_AddNumberToObject(o, "max", (double) v.max);
        }
        if (v.step) cJSON_AddNumberToObject(o, "step", (double) v.step);
        break;
    case BITBANG_SETTING_ENUM: {
        if (s->get_str) {
            const char *sv = s->get_str();
            if (sv) cJSON_AddStringToObject(o, "v", sv);
        }
        cJSON *arr = cJSON_AddArrayToObject(o, "o");
        for (const char *const *c = v.choices; c && *c; c++) {
            cJSON_AddItemToArray(arr, cJSON_CreateString(*c));
        }
        break;
    }
    case BITBANG_SETTING_STR:
        /* A secret is sent like any other string, and the page masks it.
         * Keeping it from the page made the box show something other than
         * what it held. */
        if (s->secret) cJSON_AddBoolToObject(o, "secret", true);
        if (s->get_str) {
            const char *sv = s->get_str();
            if (sv) cJSON_AddStringToObject(o, "v", sv);
            /* Written but not in force yet. Only when it differs, so the
             * absence of `pv` says nothing is waiting. */
            const char *pv = s->get_pending_str ? s->get_pending_str() : NULL;
            if (pv && (!sv || strcmp(pv, sv) != 0)) {
                cJSON_AddStringToObject(o, "pv", pv);
            }
        }
        if (s->maxlen) cJSON_AddNumberToObject(o, "maxlen", s->maxlen);
        break;
    case BITBANG_SETTING_ACTION:
        if (s->confirm) cJSON_AddStringToObject(o, "confirm", s->confirm);
        break;
    }

    if (s->reboot) cJSON_AddBoolToObject(o, "rb", true);
    /* This value moves with nobody writing it, so the version counter says
     * nothing about it. A page that wants it current has to ask. */
    if (s->live) cJSON_AddBoolToObject(o, "live", true);
    /* Describes the hardware, so a page can say so and keep it out of a
     * restore's reach as the device does. */
    if (s->config) cJSON_AddBoolToObject(o, "cfg", true);
    if (!bb_setting_writable(s)) {
        if (s->ro_reason) cJSON_AddStringToObject(o, "ro", s->ro_reason);
        else              cJSON_AddBoolToObject(o, "ro", true);
    }
    return o;
}

/* `group` NULL is the whole declaration; otherwise one tab, for a scoped
 * reload. Order is registration order, which is what decides tab order.
 *
 * `version` is passed in rather than read here, and the caller must have read
 * it *before* asking for the document. Stamping it afterwards is the way this
 * goes quietly wrong: a write landing mid-build would put the new number on old
 * content, and that page would never refetch again -- stale forever with
 * nothing to notice it. Read first and the error runs the other way, an older
 * number on newer content, costing one needless refetch. */
static char *build_declaration(const char *group, uint32_t version, uint64_t mask)
{
    cJSON *doc = cJSON_CreateObject();
    if (doc == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(doc, "rev", (double) version);
    cJSON *arr = cJSON_AddArrayToObject(doc, "settings");
    /* Across the whole walk, not per entry. A refine hook reads other settings,
       so entries built either side of a write would disagree with each other --
       which is the one way this document can describe a state that never was. */
    lock();
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            const bitbang_setting_t *s = &s_tables[t].settings[i];
            if (group != NULL &&
                (s->group == NULL || strcmp(s->group, group) != 0)) {
                continue;
            }
            if (!row_shown(s, mask)) {
                continue;
            }
            cJSON *e = describe(s);
            if (e != NULL) {
                cJSON_AddItemToArray(arr, e);
            }
        }
    }
    unlock();
    char *out = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    return out;
}

/* -- setting a value -- */

static char *reply(int *status, int code, cJSON *o)
{
    *status = code;
    char *s = (o != NULL) ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    return s;
}

static char *fail(int *status, int code, const char *key, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        *status = 500;
        return NULL;
    }
    if (key) cJSON_AddStringToObject(o, "k", key);
    cJSON_AddStringToObject(o, "error", msg);
    return reply(status, code, o);
}

/* The reply carries the value the device holds now, which is not always the
 * value that was sent: a setter may quantize within the range. A caller
 * displays what comes back rather than what it sent, or the two drift. */
/* The current value, in its own type. NULL for an ACTION, which has none. */
static cJSON *value_of(const bitbang_setting_t *s)
{
    switch (s->type) {
    case BITBANG_SETTING_BOOL:
        return s->get_bool ? cJSON_CreateBool(s->get_bool()) : NULL;
    case BITBANG_SETTING_INT:
        return s->get_int ? cJSON_CreateNumber((double) s->get_int()) : NULL;
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR: {
        if (s->get_str == NULL) {
            return NULL;
        }
        const char *v = s->get_str();
        return v ? cJSON_CreateString(v) : NULL;
    }
    case BITBANG_SETTING_ACTION:
    default:
        return NULL;
    }
}

cJSON *bitbang_settings_get(const char *key)
{
    const bitbang_setting_t *s = key ? find(key) : NULL;
    return s ? value_of(s) : NULL;
}

static char *ok_value(int *status, const bitbang_setting_t *s)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        *status = 500;
        return NULL;
    }
    cJSON_AddStringToObject(o, "k", s->key);

    cJSON *v = value_of(s);
    if (v != NULL) {
        cJSON_AddItemToObject(o, "v", v);
    }
    /* Staged rather than in force: both, as the declaration sends them.
       Without it the page took the reply's `v` as the answer, dropped the
       pending value it had, and showed the old network in the field until
       its next poll put it back. */
    if (s->type == BITBANG_SETTING_STR && s->get_pending_str != NULL) {
        const char *sv = s->get_str ? s->get_str() : NULL;
        const char *pv = s->get_pending_str();
        if (pv && (!sv || strcmp(pv, sv) != 0)) {
            cJSON_AddStringToObject(o, "pv", pv);
        }
    }

    /* An action still running when it answered. Asked of refine now, after
       run, because run is what started it -- so the page can keep the button
       busy from this reply on, rather than learn it from a fetch that, for
       Wi-Fi's Apply, races the device leaving the network. */
    if (s->type == BITBANG_SETTING_ACTION && s->refine != NULL) {
        bitbang_setting_view_t view = view_of(s);
        s->refine(&view);
        if (view.busy) {
            cJSON_AddBoolToObject(o, "busy", true);
            if (view.why != NULL) cJSON_AddStringToObject(o, "why", view.why);
        }
    }
    if (s->type == BITBANG_SETTING_ACTION && s->done != NULL) {
        cJSON_AddStringToObject(o, "msg", s->done);
    }

    /* The version this write produced. Without it the writer's next poll sees
       a number it does not recognize and refetches the change it just made and
       has already applied. */
    cJSON_AddNumberToObject(o, "rev", (double) s_version);

    /* Whatever the setter asked for, if it asked. The wire is unchanged: a
       string names a tab, true means the whole declaration. */
    if (s_invalidate_asked) {
        if (s_invalidate_group != NULL) {
            cJSON_AddStringToObject(o, "reload", s_invalidate_group);
        } else {
            cJSON_AddBoolToObject(o, "reload", true);
        }
    }
    return reply(status, 200, o);
}

/* Validate a value against its declaration and hand it to the setter.
 *
 * The one place a value is checked, whichever door it came in. Everything
 * here used to live in the POST path, which meant a programmatic setter
 * added beside it would have skipped the read-only check and the range --
 * two authorities on the same question from the first day.
 *
 * The message is the whole guidance a caller gets: there is no pattern in
 * the declaration for anyone to have checked first, so the range goes in the
 * text rather than in structured fields only the page could read. */
static esp_err_t dispatch_value(const bitbang_setting_t *s, const cJSON *v,
                                char *err, size_t errlen)
{
    /* Re-checked here, never trusted from the caller: the declaration is a
     * rendering hint and the request arrives from whatever asked. */
    if (!bb_setting_writable(s)) {
        snprintf(err, errlen, "%s", s->ro_reason ? s->ro_reason : "read-only");
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* The same view the page was sent, recomputed now, because a page is wrong
     * for as long as the next poll takes to arrive: a range it believes is
     * 4..63 may have narrowed to 4..40 since. Validating against the
     * declaration would accept 50 -- the device announcing a limit and then not
     * holding anyone to it, which is the worse half of having said so.
     *
     * Ranges and choices only. `enabled` is deliberately *not* enforced here,
     * and this did enforce it, which broke reset: automatic gain restores to
     * true first, that disables the manual gain, and the manual gain's own
     * default is then refused -- so "restore defaults" left a tab not at its
     * defaults and said it had succeeded.
     *
     * The deeper reason it was wrong is what `enabled` means. It is an
     * affordance, not a constraint on the value: almost always "this has no
     * effect right now", and a manual gain while automatic gain is on is
     * precisely that -- the stored value is what takes effect when automatic is
     * switched off, so it is meaningful to set and meaningless to refuse.
     * Writing it is harmless, which is why the stale-page case this was
     * defending against did not need defending.
     *
     * A setting that genuinely must refuse is the author's call and the author's
     * line to write: return ESP_ERR_INVALID_STATE from the setter, which the
     * HTTP door answers with 409. */
    bitbang_setting_view_t view = view_of(s);
    if (s->refine != NULL) {
        s->refine(&view);
    }

    switch (s->type) {
    case BITBANG_SETTING_ACTION:
        /* A verb takes no value, and v is ignored rather than rejected --
         * the wire has always sent {k} alone and never read it here. */
        return s->run(err, errlen);

    case BITBANG_SETTING_BOOL:
        if (!cJSON_IsBool(v)) {
            snprintf(err, errlen, "expected true or false");
            return ESP_ERR_INVALID_ARG;
        }
        return s->set_bool(cJSON_IsTrue(v), err, errlen);

    case BITBANG_SETTING_INT: {
        if (!cJSON_IsNumber(v)) {
            snprintf(err, errlen, "expected a number");
            return ESP_ERR_INVALID_ARG;
        }
        long n = (long) v->valuedouble;
        if (view.min != view.max && (n < view.min || n > view.max)) {
            snprintf(err, errlen, "out of range, %ld to %ld", view.min, view.max);
            return ESP_ERR_INVALID_ARG;
        }
        return s->set_int(n, err, errlen);
    }

    case BITBANG_SETTING_ENUM: {
        if (!cJSON_IsString(v)) {
            snprintf(err, errlen, "expected one of the choices");
            return ESP_ERR_INVALID_ARG;
        }
        const char *sv = cJSON_GetStringValue(v);
        /* The view's choices, so a hook that narrows the list is honored on
           the way in as well as on the way out. */
        for (const char *const *c = view.choices; c && *c; c++) {
            if (strcmp(*c, sv) == 0) {
                return s->set_str(sv, err, errlen);
            }
        }
        snprintf(err, errlen, "not one of the choices");
        return ESP_ERR_INVALID_ARG;
    }

    case BITBANG_SETTING_STR: {
        if (!cJSON_IsString(v)) {
            snprintf(err, errlen, "expected a string");
            return ESP_ERR_INVALID_ARG;
        }
        const char *sv = cJSON_GetStringValue(v);
        if (s->maxlen && (int) strlen(sv) > s->maxlen) {
            snprintf(err, errlen, "too long, %d characters at most", s->maxlen);
            return ESP_ERR_INVALID_ARG;
        }
        return s->set_str(sv, err, errlen);
    }

    default:
        /* Unreachable -- every type in the enum is handled above. ESP_FAIL and
         * not ESP_ERR_INVALID_STATE, which now means "a condition is against
         * this" and would dress an internal inconsistency as a 409 the caller
         * could do something about. */
        snprintf(err, errlen, "unhandled type");
        return ESP_FAIL;
    }
}

/* The dispatch, plus the one bookkeeping entry that has to happen on every
 * write however it arrived.
 *
 * A wrapper rather than a bump before each `return s->set_*(...)`, because the
 * dispatch ends in eight tail calls and the ninth would be the one somebody
 * forgot. Every door -- a POST, a reset, an import, bitbang_settings_set from
 * the application -- reaches a write only through here, which is the property
 * that makes a single counter believable. */
esp_err_t bb_setting_apply(const bitbang_setting_t *s, const cJSON *v,
                           char *err, size_t errlen)
{
    lock();
    esp_err_t rc = dispatch_value(s, v, err, errlen);
    if (rc == ESP_OK) {
        s_version++;
        /* After the setter said yes, never before: flash has no business
         * remembering a value the hardware refused. Reading the value back
         * rather than saving `v` for the same reason -- a setter is entitled to
         * clamp or round what it was given, and what comes back is what the
         * device will actually be restored to. */
        bb_persist_on_write(s);
    }
    unlock();
    return rc;
}

cJSON *bitbang_settings_export(void)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return NULL;
    }
    /* One moment, for the same reason a declaration is. */
    lock();
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            const bitbang_setting_t *s = &s_tables[t].settings[i];

            /* Readonly values are in, even though import cannot use them.
               An export is a record as much as a restore point: the URL and
               the firmware it was running are the context that makes the
               writable half worth reading. Import knows to expect them and
               does not count them as skipped.

               A verb stays out. It has no value, so there is nothing to
               record and nothing to restore. */
            if (s->type == BITBANG_SETTING_ACTION) {
                continue;
            }
            /* Never a secret: "an export cannot carry a credential" is a
               property worth stating where it is relied on. */
            if (s->secret) {
                continue;
            }
            /* Nor a value this module doesn't keep, or one that moves by
               itself. The first is its owner's, kept its owner's way: the
               Wi-Fi network, which bb_wifi.c stores once it has worked. The
               second is a reading of the moment -- signal, uptime, the
               network joined -- not part of how a device is set up. Together
               they keep Wi-Fi out entirely, so a file copied between boards
               is the same file whatever network made it; getting a board on
               a network is the installer's step. */
            if (s->no_save || s->live) {
                continue;
            }
            cJSON *v = value_of(s);
            if (v != NULL) {
                cJSON_AddItemToObject(o, s->key, v);
            }
        }
    }
    unlock();
    return o;
}

esp_err_t bitbang_settings_import(const cJSON *doc, int *applied, int *skipped)
{
    if (!cJSON_IsObject(doc)) {
        return ESP_ERR_INVALID_ARG;
    }

    int ok = 0, expected = 0;
    char err[BITBANG_SETTINGS_ERR_MAX] = "";

    /* Declaration order, not document order, so a table author controls the
       sequence where one setting affects what another will accept. Walking
       the declaration also means an unknown key in the document is never
       reached, which is the skip it should be. */
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            const bitbang_setting_t *s = &s_tables[t].settings[i];

            /* Explicitly, not by absence. A round-tripped export carries no
               actions, but a hand-edited or hostile document can name one,
               and an import that ran factory_reset because it appeared as a
               key would be indefensible. */
            if (s->type == BITBANG_SETTING_ACTION) {
                continue;
            }

            const cJSON *v = cJSON_GetObjectItem(doc, s->key);
            if (v == NULL) {
                continue;               /* absent: left as it is */
            }

            /* Readonly keys are expected, not anomalies. Export carries them
               on purpose, so counting them as skipped would report "6
               applied, 5 skipped" on a clean round trip and read as damage. */
            if (!bb_setting_writable(s)) {
                expected++;
                continue;
            }

            /* Refusals are skips, not failures. A range that narrowed
               between firmwares makes a once-valid value invalid, which is
               information rather than a reason to discard the rest of the
               document -- and nothing can be rolled back once a setter has
               touched hardware. */
            esp_err_t rc = bb_setting_apply(s, v, err, sizeof(err));
            if (rc == ESP_OK) {
                ok++;
            } else {
                ESP_LOGW(TAG, "import %s: %s", s->key,
                         err[0] ? err : esp_err_to_name(rc));
            }
        }
    }

    /* Whatever is left over: a key this firmware has never heard of, or one
       that refused. Both are worth reporting; neither is worth failing on. */
    int members = cJSON_GetArraySize(doc);
    int missed  = members - ok - expected;
    if (missed < 0) missed = 0;
    if (applied != NULL) *applied = ok;
    if (skipped != NULL) *skipped = missed;
    ESP_LOGI(TAG, "import: %d applied, %d skipped, %d readonly", ok, missed,
             expected);
    return ESP_OK;
}

/* Text as a value of the setting's own type.
 *
 * The one parser for the three places a value arrives as a string: a declared
 * default, a default read at registration, and a value loaded back out of NVS.
 * All three then go through bb_setting_apply like anything else -- which means a
 * value outside its own declared range is refused rather than quietly applied,
 * and whoever wrote it down hears about it. */
cJSON *bb_setting_text_as_value(const bitbang_setting_t *s, const char *text)
{
    if (text == NULL) {
        return NULL;
    }
    switch (s->type) {
    case BITBANG_SETTING_BOOL:
        return cJSON_CreateBool(strcmp(text, "true") == 0 ||
                                strcmp(text, "1") == 0);
    case BITBANG_SETTING_INT:
        return cJSON_CreateNumber((double) strtol(text, NULL, 10));
    case BITBANG_SETTING_ENUM:
    case BITBANG_SETTING_STR:
        return cJSON_CreateString(text);
    case BITBANG_SETTING_ACTION:
    default:
        return NULL;            /* a verb has no value to go back to */
    }
}

static esp_err_t reset_one(const bitbang_setting_t *s, char *err, size_t errlen)
{
    cJSON *v = bb_setting_text_as_value(s, default_of(s));
    if (v == NULL) {
        snprintf(err, errlen, "no default");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t rc = bb_setting_apply(s, v, err, errlen);
    cJSON_Delete(v);
    return rc;
}

static esp_err_t reset_rows(const char *group, uint64_t mask);

esp_err_t bitbang_settings_reset(const char *key, const char *group)
{
    char err[BITBANG_SETTINGS_ERR_MAX] = "";

    if (key == NULL) {
        /* The app's own call: it is the device, and may do anything. */
        return reset_rows(group, BB_ACCESS_ALL);
    }
    const bitbang_setting_t *s = find(key);
    if (s == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t rc = reset_one(s, err, sizeof(err));
    if (rc == ESP_OK) {
        ESP_LOGI(TAG, "reset %s to %s", s->key, default_of(s));
    }
    return rc;
}

/* A group, or everything, as far as `mask` may change. One refusing is not a
 * reason to leave the rest as they were, so failures are logged and the sweep
 * continues -- the same stance import takes, and for the same reason: there
 * is no rollback available once a setter has touched hardware. */
static esp_err_t reset_rows(const char *group, uint64_t mask)
{
    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    int n = 0;
    for (size_t t = 0; t < s_table_count; t++) {
        for (size_t i = 0; i < s_tables[t].count; i++) {
            const bitbang_setting_t *s = &s_tables[t].settings[i];
            /* A fact about the board, not a preference: see `config`. */
            if (default_of(s) == NULL || s->config) {
                continue;
            }
            if (!bb_access_has(mask, see_of(s)) || !bb_access_has(mask, access_of(s))) {
                continue;
            }
            if (group != NULL &&
                (s->group == NULL || strcmp(s->group, group) != 0)) {
                continue;
            }
            esp_err_t rc = reset_one(s, err, sizeof(err));
            if (rc == ESP_OK) {
                n++;
            } else {
                ESP_LOGW(TAG, "reset %s: %s", s->key,
                         err[0] ? err : esp_err_to_name(rc));
            }
        }
    }
    ESP_LOGI(TAG, "reset %d setting%s in %s", n, n == 1 ? "" : "s",
             group ? group : "every tab");
    return ESP_OK;
}

esp_err_t bitbang_settings_set(const char *key, const cJSON *value,
                               char *err, size_t errlen)
{
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    s_invalidate_group = NULL;
    s_invalidate_asked = false;
    if (key == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const bitbang_setting_t *s = find(key);
    if (s == NULL) {
        snprintf(err, errlen, "unknown");
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t rc = bb_setting_apply(s, value, err, errlen);
    if (rc == ESP_OK) {
        ESP_LOGI(TAG, "set %s", key);
    }
    return rc;
}

esp_err_t bitbang_settings_preset(const char *key, const cJSON *value,
                                  char *err, size_t errlen)
{
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    if (key == NULL || value == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (find(key) != NULL) {
        return bitbang_settings_set(key, value, err, errlen);
    }

    /* Not declared yet: kept as the text registration reads back, which is
     * the text a setting saves -- true/false, a whole number, or the string.
     * Checked against the declaration then, through the front door, as any
     * saved value is. */
    char text[BB_STORE_VALUE_MAX];
    int len;
    if (cJSON_IsBool(value)) {
        len = snprintf(text, sizeof(text), "%s", cJSON_IsTrue(value) ? "true" : "false");
    } else if (cJSON_IsNumber(value)) {
        double d = value->valuedouble;
        if (d != (double) (long) d) {
            snprintf(err, errlen, "expected a whole number");
            return ESP_ERR_INVALID_ARG;
        }
        len = snprintf(text, sizeof(text), "%ld", (long) d);
    } else if (cJSON_IsString(value)) {
        len = snprintf(text, sizeof(text), "%s", value->valuestring);
    } else {
        snprintf(err, errlen, "expected a number, true or false, or text");
        return ESP_ERR_INVALID_ARG;
    }
    if (len < 0 || len >= (int) sizeof(text)) {
        snprintf(err, errlen, "too long to keep");
        return ESP_ERR_INVALID_ARG;
    }
    char ns[BB_STORE_KEY_MAX];
    const char *name;
    if (!bb_store_locate(key, ns, &name)) {
        snprintf(err, errlen, "no place to keep it");
        return ESP_ERR_INVALID_ARG;
    }
    if (!bb_store_put(key, text)) {
        snprintf(err, errlen, "could not be kept");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "preset %s", key);
    return ESP_OK;
}

bool bitbang_settings_stored(const char *key, char *buf, size_t n)
{
    return key != NULL && buf != NULL && n > 0 && bb_store_get(key, buf, n);
}

/* Status for a failure from bb_setting_apply, so the two doors agree on which
 * refusals are the caller's fault. */
static int status_for(esp_err_t rc, const char *err)
{
    switch (rc) {
    case ESP_ERR_NOT_FOUND:     return 404;
    case ESP_ERR_NOT_SUPPORTED: return 403;   /* readonly: never, by declaration */
    case ESP_ERR_INVALID_ARG:   return 400;   /* the value does not fit */
    /* A setter refusing because of state: the value is fine and the setting is
     * writable, but something about the moment is against it. Nothing in this
     * module returns it -- a disabled setting is still writable, since disabling
     * says the value has no effect rather than that it may not be stored -- so
     * this is here for a setter that has a reason of its own. Three answers a
     * caller can act on differently, where 400 for all of them says only "no". */
    case ESP_ERR_INVALID_STATE: return 409;
    default:                    return err && err[0] ? 400 : 500;
    }
}

static char *apply(const cJSON *req, uint64_t mask, int *status)
{
    const cJSON *k = cJSON_GetObjectItem(req, "k");
    if (!cJSON_IsString(k)) {
        return fail(status, 400, NULL, "no key");
    }
    const char *key = cJSON_GetStringValue(k);

    /* A row this session can't see is answered as no row at all; one it can
     * see but not change, plainly. */
    const bitbang_setting_t *s = find(key);
    if (s != NULL && !bb_access_has(mask, see_of(s))) {
        return fail(status, 404, key, "no such setting");
    }
    if (s != NULL && !bb_access_has(mask, access_of(s))) {
        return fail(status, 403, key, "The owner link can change this");
    }

    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    esp_err_t rc = bitbang_settings_set(key, cJSON_GetObjectItem(req, "v"),
                                        err, sizeof(err));
    if (rc != ESP_OK) {
        return fail(status, status_for(rc, err), key, err[0] ? err : "refused");
    }
    return ok_value(status, find(key));
}

/* -- the entry point -- */

/* Only ?g= is understood, and only its first value. Anything else is ignored
 * rather than rejected: a query string is not a place to be strict. */
static const char *group_from_query(const char *query, char *buf, size_t len)
{
    if (query == NULL) {
        return NULL;
    }
    const char *p = strstr(query, "g=");
    if (p == NULL || (p != query && p[-1] != '&')) {
        return NULL;
    }
    p += 2;
    size_t i = 0;
    while (*p && *p != '&' && i + 1 < len) {
        /* Tab labels are ordinary text and travel percent-encoded. Only the
         * two escapes a label realistically produces are decoded. */
        if (*p == '+') {
            buf[i++] = ' '; p++;
        } else if (p[0] == '%' && isxdigit((unsigned char) p[1]) &&
                                  isxdigit((unsigned char) p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            buf[i++] = (char) strtol(hex, NULL, 16);
            p += 3;
        } else {
            buf[i++] = *p++;
        }
    }
    buf[i] = '\0';
    return (i > 0) ? buf : NULL;
}

/* "?rev=47" -- a pointer at the digits, or NULL. No buffer, because the caller
 * parses the number immediately; nothing here outlives the call.
 *
 * Matched from the start of a parameter, the way has_flag is, so a tab whose
 * name happens to contain "rev=" cannot be mistaken for one.
 *
 * Called rev rather than v because a write's reply is a flat object that
 * already uses "v" for the setting's value. Two keys spelled alike in one
 * object is legal JSON that every parser resolves silently, and the wrong one
 * wins -- this had the collision in it for about ten minutes. */
static const char *version_from_query(const char *query)
{
    if (query == NULL) {
        return NULL;
    }
    for (const char *p = query; p != NULL; p = strchr(p, '&')) {
        if (*p == '&') p++;
        if (strncmp(p, "rev=", 4) == 0) {
            return p + 4;
        }
    }
    return NULL;
}

/* A bare flag in the query, as in "?reset" or "?reset&g=Camera". Matched on a
 * whole parameter so "g=export" is not mistaken for one. */
static bool has_flag(const char *query, const char *name)
{
    if (query == NULL) {
        return false;
    }
    size_t n = strlen(name);
    for (const char *p = query; p != NULL; p = strchr(p, '&')) {
        if (*p == '&') p++;
        if (strncmp(p, name, n) == 0 && (p[n] == '\0' || p[n] == '&' || p[n] == '=')) {
            return true;
        }
    }
    return false;
}

char *bitbang_settings_handle(const char *method, const char *query,
                            const char *body, size_t body_len,
                            uint64_t access, int *status)
{
    char gbuf[48];
    const char *group = group_from_query(query, gbuf, sizeof(gbuf));

    /* No settings.read, no settings page: not even its version. */
    if (!bb_access_has(access, BB_ACCESS_SETTINGS_READ)) {
        return fail(status, 403, NULL, "this link has no settings page");
    }

    if (method != NULL && strcasecmp(method, "POST") == 0) {
        /* Reset takes no body: the whole request is "put these back". It
           answers with the re-read declaration, because every value on the
           tab just changed and the page has to redraw it anyway -- and that
           is a document the page already knows how to apply. */
        if (has_flag(query, "reset")) {
            /* The owner's: it acts on the whole device, and a guest's press
               would undo the owner's choices too. */
            if (!bb_access_has(access, BB_ACCESS_SETTINGS_ADMIN)) {
                return fail(status, 403, NULL, "The owner link can restore defaults");
            }
            reset_rows(group, access);
            /* After the reset, so the stamp is the version the reset produced
               rather than the one the caller was holding. */
            char *doc = build_declaration(group, s_version, access);
            if (doc == NULL) {
                *status = 500;
                return NULL;
            }
            *status = 200;
            return doc;
        }

        if (body == NULL || body_len == 0) {
            return fail(status, 400, NULL, "no body");
        }
        cJSON *req = cJSON_ParseWithLength(body, body_len);
        if (req == NULL) {
            return fail(status, 400, NULL, "body is not JSON");
        }

        if (has_flag(query, "import")) {
            if (!bb_access_has(access, BB_ACCESS_BACKUP)) {
                cJSON_Delete(req);
                return fail(status, 403, NULL, "The owner link can import settings");
            }
            int applied = 0, skipped = 0;
            esp_err_t rc = bitbang_settings_import(req, &applied, &skipped);
            cJSON_Delete(req);
            if (rc != ESP_OK) {
                return fail(status, 400, NULL, "not a settings document");
            }
            cJSON *o = cJSON_CreateObject();
            if (o == NULL) { *status = 500; return NULL; }
            cJSON_AddNumberToObject(o, "applied", applied);
            cJSON_AddNumberToObject(o, "skipped", skipped);
            return reply(status, 200, o);
        }

        char *out = apply(req, access, status);
        cJSON_Delete(req);
        return out;
    }

    if (method != NULL && strcasecmp(method, "GET") != 0) {
        return fail(status, 405, NULL, "GET or POST");
    }

    /* Values rather than the declaration. Readonly ones are in -- an export
       is a record as much as a restore point. */
    if (has_flag(query, "export")) {
        if (!bb_access_has(access, BB_ACCESS_BACKUP)) {
            return fail(status, 403, NULL, "The owner link can export settings");
        }
        cJSON *o = bitbang_settings_export();
        if (o == NULL) {
            *status = 500;
            return NULL;
        }
        return reply(status, 200, o);
    }

    /* Read before anything is built, and before the ?v= comparison, so both the
       answer and the stamp describe the same moment. See build_declaration. */
    uint32_t version = s_version;

    /* "I already have version N." When that is still the version, the reply is
       the version alone: no settings key, no getters called, no 2 KB document.
       A page polls this while it is visible, and the answer is almost always
       that nothing changed.
     *
       In the query rather than If-None-Match, and a small body rather than 304.
       ETag is the idiomatic spelling and buys nothing here -- the request goes
       browser, service worker, data channel, device, with no cache in between
       to understand it -- while a header would need this function to see and
       return headers, which it cannot, and an empty-bodied 304 would be a new
       case for the SWSP response path. Ten bytes against two mechanisms. */
    const char *vq = version_from_query(query);
    if (vq != NULL) {
        char *end = NULL;
        unsigned long have = strtoul(vq, &end, 10);
        if (end != vq && have == (unsigned long) version) {
            cJSON *o = cJSON_CreateObject();
            if (o == NULL) {
                *status = 500;
                return NULL;
            }
            cJSON_AddNumberToObject(o, "rev", (double) version);
            return reply(status, 200, o);
        }
    }

    char *doc = build_declaration(group, version, access);
    if (doc == NULL) {
        *status = 500;
        return NULL;
    }
    *status = 200;
    return doc;
}

