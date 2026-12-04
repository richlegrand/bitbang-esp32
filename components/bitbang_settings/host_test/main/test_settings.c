/*
 * The settings wire protocol, on the host.
 *
 * Runs the real bitbang_settings.c against the real cJSON and the real FreeRTOS
 * POSIX port, with no device and no browser. Every assertion here is about the
 * bytes a browser would receive or the state a write would leave behind, which
 * is the half of this component that is protocol rather than hardware --
 * builtins.c reads netif and heap_caps and is left out of the linux build.
 *
 * Three of these were written after the defects they describe, which is the
 * honest reason they exist:
 *
 *   - a reset that skipped a setting a refine hook had disabled, so "restore
 *     defaults" left a tab not at its defaults and reported success
 *   - the shape of the reset reply, which the page read as a bare array
 *   - the revision, which nothing else checks at all
 */
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include "unity.h"
#include "cJSON.h"
#include "bitbang_settings.h"

/* A table with the two shapes that matter: a plain bool, and an int gated by it
 * through a refine hook. Small on purpose -- this is testing the dispatch, and a
 * table exercising every widget belongs on a device where someone can see it. */
static bool s_auto = true;
static long s_gain = 8;

static bool auto_get(void) { return s_auto; }
static esp_err_t auto_set(bool v, char *e, size_t n) { (void) e; (void) n; s_auto = v; return ESP_OK; }
static long gain_get(void) { return s_gain; }
static esp_err_t gain_set(long v, char *e, size_t n) { (void) e; (void) n; s_gain = v; return ESP_OK; }

static void gain_refine(bitbang_setting_view_t *v)
{
    if (s_auto) {
        v->enabled = false;
        v->why = "automatic gain is on";
    }
}

static const bitbang_setting_t TABLE[] = {
    { .key = "auto", .type = BITBANG_SETTING_BOOL, .group = "G", .defval = "true",
      .panel = "elsewhere",
      .get_bool = auto_get, .set_bool = auto_set },
    { .key = "gain", .type = BITBANG_SETTING_INT, .group = "G", .section = "Gain",
      .min = 0, .max = 30, .step = 1, .defval = "8",
      .get_int = gain_get, .set_int = gain_set, .refine = gain_refine },
};

/* A second table, for what registration does about defaults and saved values.
 * Separate from TABLE because those two declare defaults of their own and these
 * two deliberately do not -- declaring none is how a table says "the default is
 * whatever this reads as when you register me", which is the case a sensor's
 * controls are in and the case worth testing.
 *
 * Its own keys, too: two settings under one key is ambiguous and registration
 * says so, and a test that tripped that warning would be testing the warning. */
static long s_kept = 0;
static long s_bounded = 0;

static long kept_get(void) { return s_kept; }
static esp_err_t kept_set(long v, char *e, size_t n) { (void) e; (void) n; s_kept = v; return ESP_OK; }
static long bounded_get(void) { return s_bounded; }
static esp_err_t bounded_set(long v, char *e, size_t n) { (void) e; (void) n; s_bounded = v; return ESP_OK; }

static const bitbang_setting_t KEPT[] = {
    { .key = "kept", .type = BITBANG_SETTING_INT, .group = "K",
      .get_int = kept_get, .set_int = kept_set },
    { .key = "bounded", .type = BITBANG_SETTING_INT, .group = "K",
      .min = 0, .max = 30, .step = 1,
      .get_int = bounded_get, .set_int = bounded_set },
};

/* A third table, for INIT_DEFAULTS: one row that declares a default and one
 * that does not, so registration has both cases in front of it and has to tell
 * them apart. The declared one should be applied, the other left alone. */
static long s_forced = 0;
static long s_untouched = 0;

static long forced_get(void) { return s_forced; }
static esp_err_t forced_set(long v, char *e, size_t n) { (void) e; (void) n; s_forced = v; return ESP_OK; }
static long untouched_get(void) { return s_untouched; }
static esp_err_t untouched_set(long v, char *e, size_t n) { (void) e; (void) n; s_untouched = v; return ESP_OK; }

static long s_chosen = 0;
static long chosen_get(void) { return s_chosen; }
static esp_err_t chosen_set(long v, char *e, size_t n) { (void) e; (void) n; s_chosen = v; return ESP_OK; }

static const bitbang_setting_t FORCED[] = {
    { .key = "forced", .type = BITBANG_SETTING_INT, .group = "F", .defval = "5",
      .get_int = forced_get, .set_int = forced_set },
    { .key = "untouched", .type = BITBANG_SETTING_INT, .group = "F",
      .get_int = untouched_get, .set_int = untouched_set },
    /* Declares a default and has a saved value, so it is where the two meet. */
    { .key = "chosen", .type = BITBANG_SETTING_INT, .group = "F", .defval = "5",
      .get_int = chosen_get, .set_int = chosen_set },
};

/* A component's table: keys of the form <protocol>.<key>, registered through
 * bitbang_settings_register_component. One row, seeded before registration
 * like KEPT's, so restoring under a dotted key is tested the same way. */
static long s_comp = 0;
static long comp_get(void) { return s_comp; }
static esp_err_t comp_set(long v, char *e, size_t n) { (void) e; (void) n; s_comp = v; return ESP_OK; }

static const bitbang_setting_t COMPONENT[] = {
    { .key = "proto.kept", .type = BITBANG_SETTING_INT, .group = "C",
      .get_int = comp_get, .set_int = comp_set },
};

/* A board profile's shape: settings an installer presets while the device is
 * still provisioning, before the table that declares them has registered. */
static long s_pin = -1;
static bool s_low = false;
static long pin_get(void) { return s_pin; }
static esp_err_t pin_set(long v, char *e, size_t n) { (void) e; (void) n; s_pin = v; return ESP_OK; }
static bool low_get(void) { return s_low; }
static esp_err_t low_set(bool v, char *e, size_t n) { (void) e; (void) n; s_low = v; return ESP_OK; }

static const bitbang_setting_t LATER[] = {
    /* Describes the board, so a restore leaves it alone; its neighbor is
     * left unmarked, so the same reset shows both outcomes. */
    { .key = "led.pin", .type = BITBANG_SETTING_INT, .group = "L",
      .min = -1, .max = 48, .step = 1, .config = true,
      .get_int = pin_get, .set_int = pin_set },
    { .key = "led.active_low", .type = BITBANG_SETTING_BOOL, .group = "L",
      .get_bool = low_get, .set_bool = low_set },
};

/* Who may: one row of each kind the access rules tell apart
 * (device-access.md). "a.guest" is ordinary, a guest's to change; "a.owner"
 * is privileged, as every unmarked row is; "a.go" an action behind its own
 * bit; "a.secret" a secret; "a.link" a row only an owner sees; "a.status" a
 * row nobody changes; "a.board" a config row marked guest, which stays the
 * owner's anyway. */
static long s_guest = 1, s_owner = 1, s_went = 0, s_board = 0;
static long board_get(void) { return s_board; }
static esp_err_t board_set(long v, char *e, size_t n) { (void) e; (void) n; s_board = v; return ESP_OK; }
static const char *status_get(void) { return "fine"; }
static char s_secret[16] = "hunter2";
static long guest_get(void) { return s_guest; }
static esp_err_t guest_set(long v, char *e, size_t n) { (void) e; (void) n; s_guest = v; return ESP_OK; }
static long owner_get(void) { return s_owner; }
static esp_err_t owner_set(long v, char *e, size_t n) { (void) e; (void) n; s_owner = v; return ESP_OK; }
static esp_err_t go_run(char *e, size_t n) { (void) e; (void) n; s_went++; return ESP_OK; }
static const char *secret_get(void) { return s_secret; }
static esp_err_t secret_set(const char *v, char *e, size_t n)
{
    (void) e; (void) n;
    snprintf(s_secret, sizeof(s_secret), "%s", v);
    return ESP_OK;
}
static const char *link_get(void) { return "https://example/uid#share"; }

static const bitbang_setting_t GUARDED[] = {
    { .key = "a.guest", .type = BITBANG_SETTING_INT, .group = "A", .defval = "1",
      .guest = true, .no_save = true,
      .get_int = guest_get, .set_int = guest_set },
    { .key = "a.status", .type = BITBANG_SETTING_STR, .group = "A",
      .readonly = true, .get_str = status_get },
    { .key = "a.board", .type = BITBANG_SETTING_INT, .group = "A",
      .guest = true, .config = true, .no_save = true,
      .get_int = board_get, .set_int = board_set },
    { .key = "a.owner", .type = BITBANG_SETTING_INT, .group = "A", .defval = "1",
      .no_save = true,
      .get_int = owner_get, .set_int = owner_set },
    { .key = "a.go", .type = BITBANG_SETTING_ACTION, .group = "A",
      .access = BB_ACCESS_RESTART, .run = go_run },
    { .key = "a.secret", .type = BITBANG_SETTING_STR, .group = "A", .maxlen = 15,
      .secret = true, .no_save = true,
      .get_str = secret_get, .set_str = secret_set },
    { .key = "a.link", .type = BITBANG_SETTING_STR, .group = "A",
      .see = BB_ACCESS_CODES, .readonly = true, .get_str = link_get },
};

/* What each preset returned, from app_main, where they have to run: before
 * LATER registers. */
static esp_err_t s_preset_pin, s_preset_low, s_preset_fraction, s_preset_object;

/* A staged setting, the shape Wi-Fi's network name has: a write sets what is
 * waiting, and something else -- an ACTION, later -- puts it in force. */
static char s_live_net[16] = "home";
static char s_staged_net[16] = "";
static const char *net_get(void) { return s_live_net; }
static const char *net_pending(void) { return s_staged_net[0] ? s_staged_net : NULL; }
static esp_err_t net_set(const char *v, char *e, size_t n)
{
    (void) e; (void) n;
    snprintf(s_staged_net, sizeof(s_staged_net), "%s", v);
    return ESP_OK;
}

static const bitbang_setting_t STAGED[] = {
    { .key = "net", .type = BITBANG_SETTING_STR, .group = "S", .maxlen = 15,
      .no_save = true,
      .get_str = net_get, .set_str = net_set, .get_pending_str = net_pending },
};

/* From src/settings_store.h, which is the component's own and not on this
 * project's include path. Declared rather than included, because one prototype
 * is less coupling than a directory: what a test needs from the store is the
 * ability to put a value there before registration, see where a key would be
 * kept, and nothing else. The 16 is BB_STORE_KEY_MAX. */
bool bb_store_put(const char *key, const char *text);
bool bb_store_get(const char *key, char *buf, size_t n);
bool bb_store_locate(const char *key, char ns[16], const char **nvs_key);

/* -- helpers, so an assertion reads as the claim it is making -- */

/* As a session holding `mask` (bitbang_access.h). */
static cJSON *req_as(uint64_t mask, const char *method, const char *query,
                     const char *body, int *status)
{
    int st = 0;
    char *out = bitbang_settings_handle(method, query, body, body ? strlen(body) : 0,
                                        mask, status ? status : &st);
    TEST_ASSERT_NOT_NULL_MESSAGE(out, "handler returned no body");
    cJSON *j = cJSON_Parse(out);
    free(out);
    TEST_ASSERT_NOT_NULL_MESSAGE(j, "handler returned something that is not JSON");
    return j;
}

/* As the owner, which is what every test but the access ones is about. */
static cJSON *req(const char *method, const char *query, const char *body, int *status)
{
    return req_as(BB_ACCESS_ALL, method, query, body, status);
}

static cJSON *row_for(cJSON *doc, const char *key)
{
    cJSON *e = NULL;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(doc, "settings")) {
        cJSON *k = cJSON_GetObjectItem(e, "k");
        if (cJSON_IsString(k) && strcmp(k->valuestring, key) == 0) return e;
    }
    return NULL;
}

static double rev_of(cJSON *doc)
{
    cJSON *r = cJSON_GetObjectItem(doc, "rev");
    TEST_ASSERT_TRUE_MESSAGE(cJSON_IsNumber(r), "no rev on the document");
    return r->valuedouble;
}

static void reset_state(void) { s_auto = true; s_gain = 8; }

void setUp(void) {}
void tearDown(void) {}

/* -- the declaration -- */

/* a declaration carries a revision and every setting */
static void test_a_declaration_carries_a_revision_and_every_setting(void)
{
    reset_state();
    /* Asked for by group, so this stays an assertion about one table however
       many others the harness registers. It counted the whole document until
       KEPT was added for the restore tests, at which point it was asserting how
       many tables this file happens to have. */
    cJSON *d = req("GET", "g=G", NULL, NULL);
    TEST_ASSERT_EQUAL_INT(2, cJSON_GetArraySize(cJSON_GetObjectItem(d, "settings")));
    rev_of(d);
    TEST_ASSERT_EQUAL_STRING("Gain", cJSON_GetObjectItem(row_for(d, "gain"), "sec")->valuestring);
    /* A setting that names its panel says so, and one that does not says
       nothing -- the settings panel reads absent as "mine". */
    TEST_ASSERT_EQUAL_STRING("elsewhere", cJSON_GetObjectItem(row_for(d, "auto"), "p")->valuestring);
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(d, "gain"), "p"));
    cJSON_Delete(d);
}

/* a refine hook disables a row and says why */
static void test_a_refine_hook_disables_a_row_and_says_why(void)
{
    reset_state();
    cJSON *d = req("GET", NULL, NULL, NULL);
    TEST_ASSERT_TRUE(cJSON_IsFalse(cJSON_GetObjectItem(row_for(d, "gain"), "en")));
    TEST_ASSERT_EQUAL_STRING("automatic gain is on",
                             cJSON_GetObjectItem(row_for(d, "gain"), "why")->valuestring);
    cJSON_Delete(d);

    s_auto = false;
    d = req("GET", NULL, NULL, NULL);
    /* Absent rather than true: a page reading no key gets the right default. */
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(d, "gain"), "en"));
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(d, "gain"), "why"));
    cJSON_Delete(d);
}

/* -- the revision, which is the whole point of polling cheaply -- */

/* a matching revision answers without the document */
static void test_a_matching_revision_answers_without_the_document(void)
{
    reset_state();
    cJSON *d = req("GET", NULL, NULL, NULL);
    char q[32];
    snprintf(q, sizeof(q), "rev=%.0f", rev_of(d));
    cJSON_Delete(d);

    cJSON *quiet = req("GET", q, NULL, NULL);
    TEST_ASSERT_NULL_MESSAGE(cJSON_GetObjectItem(quiet, "settings"),
                             "an unchanged revision should send no settings");
    cJSON_Delete(quiet);
}

/* a write moves the revision and says so in its reply */
static void test_a_write_moves_the_revision_and_says_so_in_its_reply(void)
{
    reset_state();
    cJSON *before = req("GET", NULL, NULL, NULL);
    double r0 = rev_of(before);
    char q[32];
    snprintf(q, sizeof(q), "rev=%.0f", r0);
    cJSON_Delete(before);

    int st = 0;
    cJSON *w = req("POST", NULL, "{\"k\":\"auto\",\"v\":false}", &st);
    TEST_ASSERT_EQUAL_INT(200, st);
    TEST_ASSERT_EQUAL_DOUBLE(r0 + 1, rev_of(w));
    cJSON_Delete(w);

    cJSON *after = req("GET", q, NULL, NULL);
    TEST_ASSERT_NOT_NULL_MESSAGE(cJSON_GetObjectItem(after, "settings"),
                                 "a stale revision should get the document");
    cJSON_Delete(after);
}

/* -- writes -- */

/* a range is enforced and the message names it */
static void test_a_range_is_enforced_and_the_message_names_it(void)
{
    reset_state();
    int st = 0;
    cJSON *bad = req("POST", NULL, "{\"k\":\"gain\",\"v\":99}", &st);
    TEST_ASSERT_EQUAL_INT(400, st);
    TEST_ASSERT_NOT_NULL(strstr(cJSON_GetObjectItem(bad, "error")->valuestring, "0 to 30"));
    cJSON_Delete(bad);
}

/* a disabled setting is still writable */
static void test_a_disabled_setting_is_still_writable(void)
{
    /* The one that broke reset. `enabled` is an affordance -- it says the value
     * has no effect right now, not that it may not be stored -- and enforcing it
     * meant a gated setting could never be restored to its default. */
    reset_state();
    s_gain = 30;
    int st = 0;
    cJSON *w = req("POST", NULL, "{\"k\":\"gain\",\"v\":12}", &st);
    TEST_ASSERT_EQUAL_INT_MESSAGE(200, st, "a disabled setting refused a write");
    TEST_ASSERT_EQUAL_INT(12, s_gain);
    cJSON_Delete(w);
}

/* -- reset -- */

/* reset restores a gated setting too */
static void test_reset_restores_a_gated_setting_too(void)
{
    reset_state();
    s_auto = false;
    s_gain = 1;
    int st = 0;
    cJSON *r = req("POST", "reset&g=G", NULL, &st);
    TEST_ASSERT_NOT_NULL_MESSAGE(cJSON_GetObjectItem(r, "settings"),
                                 "reset answers with the declaration, not a bare array");
    cJSON_Delete(r);
    TEST_ASSERT_EQUAL_INT_MESSAGE(8, s_gain, "the gated setting was skipped");
    TEST_ASSERT_TRUE(s_auto);
}

/* -- export and import -- */

/* export round-trips through import */
static void test_export_round_trips_through_import(void)
{
    reset_state();
    s_gain = 21;
    s_auto = false;
    cJSON *doc = bitbang_settings_export();
    TEST_ASSERT_NOT_NULL(doc);
    /* "net" is no_save, the shape Wi-Fi's network has: its owner keeps it,
       so a file meant for other boards leaves it out. */
    TEST_ASSERT_NULL(cJSON_GetObjectItem(doc, "net"));

    s_gain = 3;
    s_auto = true;
    int applied = 0, skipped = 0;
    TEST_ASSERT_EQUAL_INT(ESP_OK, bitbang_settings_import(doc, &applied, &skipped));
    cJSON_Delete(doc);
    TEST_ASSERT_EQUAL_INT(21, s_gain);
    TEST_ASSERT_FALSE(s_auto);
    TEST_ASSERT_EQUAL_INT(0, skipped);
}

/* -- keeping values across a reboot -- */

/*
 * Both of these run against a second table registered after the store has been
 * seeded, which is what a reboot looks like from inside this module: flash
 * already holds what somebody set last time, the hardware has come up at
 * whatever value it comes up at, and registration has to take the second as the
 * default and then apply the first.
 *
 * Reachable at all because the linux build swaps store_nvs.c for store_mem.c.
 * On a device this is a power cycle and somebody watching a page.
 */

/* a saved value comes back, and the default is still what the device boots at */
static void test_a_saved_value_is_restored_without_becoming_the_default(void)
{
    /* Restored: 19 was in the store before the table registered. */
    TEST_ASSERT_EQUAL_INT(19, s_kept);

    /* And the default is 3, which is what the setting read as when the table
       registered -- not the 19 that landed a moment afterwards. This is the
       ordering the arrangement exists for: backwards, and a device configured
       once has that configuration as its factory state for good. */
    cJSON *doc = req("GET", NULL, NULL, NULL);
    cJSON *row = row_for(doc, "kept");
    TEST_ASSERT_NOT_NULL(row);
    TEST_ASSERT_EQUAL_STRING("3", cJSON_GetObjectItem(row, "d")->valuestring);
    cJSON_Delete(doc);

    /* So a reset goes back past the saved value, to how the thing arrived. */
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_reset("kept", NULL));
    TEST_ASSERT_EQUAL_INT(3, s_kept);
}

/* INIT_DEFAULTS puts the declared defaults on, and leaves the rest alone */
static void test_init_defaults_applies_a_declared_default_only(void)
{
    /* Declared "5", and the variable was 99 when the table registered. The
       table is the authority under this mode, so the device was moved to it --
       which is the point: after registration a page cannot report a default
       the device is not actually in. */
    TEST_ASSERT_EQUAL_INT(5, s_forced);

    /* No declared default, so nothing was applied and 42 stands. A default was
       read off it, though, and that reading is what reset goes back to. */
    TEST_ASSERT_EQUAL_INT(42, s_untouched);
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_set("untouched",
                                                   cJSON_CreateNumber(7),
                                                   NULL, 0));
    TEST_ASSERT_EQUAL_INT(7, s_untouched);
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_reset("untouched", NULL));
    TEST_ASSERT_EQUAL_INT(42, s_untouched);
}

/* a saved value beats a declared default, even under INIT_DEFAULTS */
static void test_a_saved_value_outranks_a_declared_default(void)
{
    /* "13" was in the store before FORCED registered, so it won over the
       declared "5". Which is the precedence the whole arrangement rests on:
       what somebody chose on this device beats what the table says a fresh one
       should look like. */
    TEST_ASSERT_EQUAL_INT(13, s_chosen);
}

/* a write is not in the store until it is flushed, and then it is */
static void test_a_write_is_batched_and_a_flush_writes_it(void)
{
    char text[32];

    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_reset("kept", NULL));
    bitbang_settings_flush();

    cJSON *v = cJSON_CreateNumber(23);
    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_set("kept", v, err, sizeof(err)));
    cJSON_Delete(v);

    /* Still the old value in the store: this is the batching, and it is the
       whole reason a slider drag is one flash write instead of ten. */
    TEST_ASSERT_TRUE(bb_store_get("kept", text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("3", text);

    bitbang_settings_flush();
    TEST_ASSERT_TRUE(bb_store_get("kept", text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("23", text);
}

/* a saved value the declaration no longer allows is refused, not applied */
static void test_a_saved_value_outside_the_declaration_is_refused(void)
{
    /* 999 was seeded against a setting declared 0..30, which is what a build
       that narrowed a range looks like to the values already in the field.
       Restoring goes through the check a POST would meet, so it is refused and
       the setting keeps the value the hardware came up with. */
    TEST_ASSERT_EQUAL_INT(7, s_bounded);
}

/* Where a key is kept, as the NVS half will be told. Asserted here because the
 * NVS half is device-only, and a key in the wrong namespace is a value that is
 * written fine and never found again. */
static void assert_locates(const char *key, const char *ns, const char *name)
{
    char got_ns[16] = "";
    const char *got_name = NULL;
    TEST_ASSERT_TRUE_MESSAGE(bb_store_locate(key, got_ns, &got_name), key);
    TEST_ASSERT_EQUAL_STRING(ns, got_ns);
    TEST_ASSERT_EQUAL_STRING(name, got_name);
}

static void assert_no_place(const char *key)
{
    char ns[16];
    const char *name;
    TEST_ASSERT_FALSE_MESSAGE(bb_store_locate(key, ns, &name), key);
}

/* an application's key and a component's land in different namespaces */
static void test_a_key_is_kept_in_its_owners_namespace(void)
{
    assert_locates("framesize", "bb_settings", "framesize");
    assert_locates("console.log_level", "bb_console", "log_level");
    /* The limits, exactly: a 12-character protocol and a 15-character name. */
    assert_locates("abcdefghijkl.x", "bb_abcdefghijkl", "x");
    assert_locates("p.abcdefghijklmno", "bb_p", "abcdefghijklmno");
    assert_locates("abcdefghijklmno", "bb_settings", "abcdefghijklmno");
}

/* and a key with no place is refused, not truncated into someone else's */
static void test_a_key_without_a_place_is_refused(void)
{
    assert_no_place("abcdefghijklm.x");      /* protocol of 13 */
    assert_no_place("p.abcdefghijklmnop");   /* name of 16 */
    assert_no_place("abcdefghijklmnop");     /* application key of 16 */
    assert_no_place(".x");
    assert_no_place("x.");
    assert_no_place("a.b.c");                /* plugin keys are not stored here yet */
    /* bb_settings is the application's namespace, so "settings.x" would be
       kept beside an application key called "x". */
    assert_no_place("settings.x");
}

/* a component's setting is restored and saved under its dotted key */
static void test_a_component_setting_round_trips(void)
{
    /* 41 was seeded under "proto.kept" before the table registered. */
    TEST_ASSERT_EQUAL_INT(41, s_comp);

    char text[16];
    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    cJSON *v = cJSON_CreateNumber(12);
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_set("proto.kept", v, err, sizeof(err)));
    cJSON_Delete(v);
    bitbang_settings_flush();
    TEST_ASSERT_TRUE(bb_store_get("proto.kept", text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("12", text);
}

/* a staged value is sent as pv beside v, and only while the two differ */
static void test_a_staged_value_is_sent_as_pending(void)
{
    s_staged_net[0] = '\0';
    cJSON *d = req("GET", "g=S", NULL, NULL);
    TEST_ASSERT_EQUAL_STRING("home", cJSON_GetObjectItem(row_for(d, "net"), "v")->valuestring);
    TEST_ASSERT_NULL_MESSAGE(cJSON_GetObjectItem(row_for(d, "net"), "pv"),
                             "pv with nothing staged");
    cJSON_Delete(d);

    cJSON *r = req("POST", NULL, "{\"k\":\"net\",\"v\":\"work\"}", NULL);
    cJSON_Delete(r);
    d = req("GET", "g=S", NULL, NULL);
    TEST_ASSERT_EQUAL_STRING("home", cJSON_GetObjectItem(row_for(d, "net"), "v")->valuestring);
    TEST_ASSERT_EQUAL_STRING("work", cJSON_GetObjectItem(row_for(d, "net"), "pv")->valuestring);
    cJSON_Delete(d);

    /* Staging what is already in force is nothing waiting. */
    snprintf(s_staged_net, sizeof(s_staged_net), "home");
    d = req("GET", "g=S", NULL, NULL);
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(d, "net"), "pv"));
    cJSON_Delete(d);
}

/* a change that happens off the request path still moves the revision */
static void test_touch_moves_the_revision(void)
{
    cJSON *d = req("GET", NULL, NULL, NULL);
    double before = rev_of(d);
    cJSON_Delete(d);

    /* Committed later, by something that is not a write -- Apply's outcome. */
    snprintf(s_live_net, sizeof(s_live_net), "work");
    bitbang_settings_touch();

    d = req("GET", NULL, NULL, NULL);
    TEST_ASSERT_TRUE_MESSAGE(rev_of(d) != before, "touch left the revision where it was");
    cJSON_Delete(d);
}

/* a value preset before its setting is declared is what the setting starts at */
static void test_a_preset_value_is_taken_up_at_registration(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, s_preset_pin);
    TEST_ASSERT_EQUAL(ESP_OK, s_preset_low);
    TEST_ASSERT_EQUAL_INT(21, s_pin);
    TEST_ASSERT_TRUE(s_low);

    /* Kept as the text a setting saves, under its owner's namespace. */
    char text[16];
    TEST_ASSERT_TRUE(bb_store_get("led.pin", text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("21", text);
    TEST_ASSERT_TRUE(bb_store_get("led.active_low", text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("true", text);

    /* And readable through the public door, declared or not. */
    TEST_ASSERT_TRUE(bitbang_settings_stored("led.pin", text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("21", text);
    TEST_ASSERT_FALSE(bitbang_settings_stored("led.never", text, sizeof(text)));
}

/* a preset that can't be kept says so, and one on a declared setting is a set */
static void test_a_preset_is_refused_or_becomes_a_set(void)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, s_preset_fraction);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, s_preset_object);

    /* Declared now, so the declaration's range applies at once. */
    char err[BITBANG_SETTINGS_ERR_MAX] = "";
    cJSON *v = cJSON_CreateNumber(99);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bitbang_settings_preset("led.pin", v, err, sizeof(err)));
    cJSON_Delete(v);
    TEST_ASSERT_EQUAL_INT(21, s_pin);
    TEST_ASSERT_TRUE_MESSAGE(err[0] != '\0', "no reason given");

    v = cJSON_CreateNumber(4);
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_preset("led.pin", v, err, sizeof(err)));
    cJSON_Delete(v);
    TEST_ASSERT_EQUAL_INT(4, s_pin);
}

/* a restore skips a config setting, and a reset of that one key does not */
static void test_a_restore_keeps_a_config_setting(void)
{
    /* Where the preset tests left them: pin 4, active low. */
    TEST_ASSERT_EQUAL_INT(4, s_pin);
    TEST_ASSERT_TRUE(s_low);

    cJSON *doc = req("GET", NULL, NULL, NULL);
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItem(row_for(doc, "led.pin"), "cfg")));
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(doc, "led.active_low"), "cfg"));
    cJSON_Delete(doc);

    /* The tab's reset, which is the whole-device one's loop narrowed. */
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_reset(NULL, "L"));
    TEST_ASSERT_EQUAL_INT(4, s_pin);
    TEST_ASSERT_FALSE(s_low);

    /* Asked for by name, it goes back to what it was at registration. */
    TEST_ASSERT_EQUAL(ESP_OK, bitbang_settings_reset("led.pin", NULL));
    TEST_ASSERT_EQUAL_INT(-1, s_pin);
}

/* -- who may -- */

/* the share link sees what it may change and what nobody changes, and
 * nothing else; the owner sees every row */
static void test_a_share_declaration_leaves_out_what_it_cannot_use(void)
{
    cJSON *doc = req_as(BB_ACCESS_SHARE, "GET", "g=A", NULL, NULL);
    TEST_ASSERT_NOT_NULL(row_for(doc, "a.guest"));
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(doc, "a.guest"), "ro"));
    TEST_ASSERT_NOT_NULL(row_for(doc, "a.status"));
    TEST_ASSERT_NULL(row_for(doc, "a.owner"));
    TEST_ASSERT_NULL(row_for(doc, "a.board"));
    TEST_ASSERT_NULL(row_for(doc, "a.go"));
    TEST_ASSERT_NULL(row_for(doc, "a.secret"));
    TEST_ASSERT_NULL(row_for(doc, "a.link"));
    TEST_ASSERT_EQUAL_INT(2, cJSON_GetArraySize(cJSON_GetObjectItem(doc, "settings")));
    cJSON_Delete(doc);

    doc = req("GET", "g=A", NULL, NULL);
    TEST_ASSERT_EQUAL_INT(7, cJSON_GetArraySize(cJSON_GetObjectItem(doc, "settings")));
    TEST_ASSERT_NULL(cJSON_GetObjectItem(row_for(doc, "a.owner"), "ro"));
    cJSON_Delete(doc);
}

/* a share write is taken only where the row's bit allows it; a row it can't
 * see is answered as if there were none */
static void test_a_share_write_is_refused_where_the_bit_is_missing(void)
{
    int st = 0;
    cJSON *r = req_as(BB_ACCESS_SHARE, "POST", NULL, "{\"k\":\"a.owner\",\"v\":5}", &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    TEST_ASSERT_EQUAL_INT(1, s_owner);
    cJSON_Delete(r);

    r = req_as(BB_ACCESS_SHARE, "POST", NULL, "{\"k\":\"a.go\"}", &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    TEST_ASSERT_EQUAL_INT(0, s_went);
    cJSON_Delete(r);

    r = req_as(BB_ACCESS_SHARE, "POST", NULL, "{\"k\":\"a.board\",\"v\":3}", &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    TEST_ASSERT_EQUAL_INT(0, s_board);
    cJSON_Delete(r);

    r = req_as(BB_ACCESS_SHARE, "POST", NULL, "{\"k\":\"a.link\",\"v\":\"x\"}", &st);
    TEST_ASSERT_EQUAL_INT(404, st);
    cJSON_Delete(r);

    r = req_as(BB_ACCESS_SHARE, "POST", NULL, "{\"k\":\"a.guest\",\"v\":7}", &st);
    TEST_ASSERT_EQUAL_INT(200, st);
    TEST_ASSERT_EQUAL_INT(7, s_guest);
    cJSON_Delete(r);

    r = req("POST", NULL, "{\"k\":\"a.go\"}", &st);
    TEST_ASSERT_EQUAL_INT(200, st);
    TEST_ASSERT_EQUAL_INT(1, s_went);
    cJSON_Delete(r);
}

/* export, import and restore defaults are the owner's, and a link with no
 * settings.read gets no page at all */
static void test_backup_and_restore_need_their_bits(void)
{
    int st = 0;
    cJSON *r = req_as(BB_ACCESS_SHARE, "GET", "export", NULL, &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    cJSON_Delete(r);

    r = req_as(BB_ACCESS_SHARE, "POST", "import", "{}", &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    cJSON_Delete(r);

    s_owner = 9;
    r = req_as(BB_ACCESS_SHARE, "POST", "reset&g=A", NULL, &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    TEST_ASSERT_EQUAL_INT(9, s_owner);
    cJSON_Delete(r);

    /* Restore with the privileged bit but not the ordinary one: the row it
     * may change goes back, the one behind the bit it lacks stays. */
    s_guest = 7;
    r = req_as(BB_ACCESS_SETTINGS_READ | BB_ACCESS_SETTINGS_ADMIN, "POST", "reset&g=A", NULL, &st);
    TEST_ASSERT_EQUAL_INT(200, st);
    TEST_ASSERT_EQUAL_INT(1, s_owner);
    TEST_ASSERT_EQUAL_INT(7, s_guest);
    cJSON_Delete(r);

    r = req_as(BB_ACCESS_APP, "GET", NULL, NULL, &st);
    TEST_ASSERT_EQUAL_INT(403, st);
    cJSON_Delete(r);
}

/* the names a mask travels as */
static void test_a_mask_travels_as_names(void)
{
    char buf[200];
    bb_access_names(BB_ACCESS_SHARE, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("app,settings.read,settings,camera,io", buf);
    size_t n = bb_access_names(BB_ACCESS_ALL, buf, 8);
    TEST_ASSERT_EQUAL_STRING("app,set", buf);
    TEST_ASSERT_TRUE(n >= 8);
    TEST_ASSERT_EQUAL_UINT64(BB_ACCESS_ALL, bb_access_for_role(BB_CODE_OWNER));
    TEST_ASSERT_EQUAL_UINT64(BB_ACCESS_SHARE, bb_access_for_role(BB_CODE_SHARE));
    TEST_ASSERT_EQUAL_UINT64(0, bb_access_for_role(BB_CODE_COUNT));
}

void app_main(void)
{
    /* AS_FOUND: these two declare defaults and the tests above assert on the
       values the variables start at, not on the declared ones. */
    bitbang_settings_register(TABLE, sizeof(TABLE) / sizeof(TABLE[0]),
                              BITBANG_SETTINGS_INIT_AS_FOUND);

    /* Seeded before the second table registers, and in this order, because the
       order is the thing under test. */
    bb_store_put("kept", "19");
    bb_store_put("bounded", "999");
    s_kept = 3;
    s_bounded = 7;
    bitbang_settings_register(KEPT, sizeof(KEPT) / sizeof(KEPT[0]),
                              BITBANG_SETTINGS_INIT_AS_FOUND);

    /* And the other mode. "forced" declares 5 and holds 99, so registration
       should move it; "untouched" declares nothing and should be left at 42;
       "chosen" declares 5 and has 13 in the store, so the store should win. */
    bb_store_put("chosen", "13");
    s_forced = 99;
    s_untouched = 42;
    s_chosen = 99;
    bitbang_settings_register(FORCED, sizeof(FORCED) / sizeof(FORCED[0]),
                              BITBANG_SETTINGS_INIT_DEFAULTS);

    bb_store_put("proto.kept", "41");
    bitbang_settings_register_component(COMPONENT,
                                        sizeof(COMPONENT) / sizeof(COMPONENT[0]),
                                        BITBANG_SETTINGS_INIT_AS_FOUND);
    bitbang_settings_register(STAGED, sizeof(STAGED) / sizeof(STAGED[0]),
                              BITBANG_SETTINGS_INIT_AS_FOUND);

    /* Presets before LATER registers, as an installer's arrive during
     * provisioning. */
    char err[BITBANG_SETTINGS_ERR_MAX];
    cJSON *v = cJSON_CreateNumber(21);
    s_preset_pin = bitbang_settings_preset("led.pin", v, err, sizeof(err));
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    s_preset_low = bitbang_settings_preset("led.active_low", v, err, sizeof(err));
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1.5);
    s_preset_fraction = bitbang_settings_preset("led.other", v, err, sizeof(err));
    cJSON_Delete(v);
    v = cJSON_CreateObject();
    s_preset_object = bitbang_settings_preset("led.other", v, err, sizeof(err));
    cJSON_Delete(v);
    bitbang_settings_register_component(LATER, sizeof(LATER) / sizeof(LATER[0]),
                                        BITBANG_SETTINGS_INIT_AS_FOUND);
    bitbang_settings_register_component(GUARDED, sizeof(GUARDED) / sizeof(GUARDED[0]),
                                        BITBANG_SETTINGS_INIT_AS_FOUND);

    /* _exit rather than returning. On the linux target FreeRTOS supplies main
     * and runs this as a task, so returning leaves the scheduler spinning with
     * nothing to schedule and the process hangs with every test already passed.
     * Plain exit() hangs there too. A test binary has nothing worth flushing,
     * and the status is what a CI step reads. */
    UNITY_BEGIN();
    RUN_TEST(test_a_declaration_carries_a_revision_and_every_setting);
    RUN_TEST(test_a_refine_hook_disables_a_row_and_says_why);
    RUN_TEST(test_a_matching_revision_answers_without_the_document);
    RUN_TEST(test_a_write_moves_the_revision_and_says_so_in_its_reply);
    RUN_TEST(test_a_range_is_enforced_and_the_message_names_it);
    RUN_TEST(test_a_disabled_setting_is_still_writable);
    RUN_TEST(test_reset_restores_a_gated_setting_too);
    RUN_TEST(test_export_round_trips_through_import);
    RUN_TEST(test_a_saved_value_is_restored_without_becoming_the_default);
    RUN_TEST(test_a_saved_value_outside_the_declaration_is_refused);
    RUN_TEST(test_a_write_is_batched_and_a_flush_writes_it);
    RUN_TEST(test_init_defaults_applies_a_declared_default_only);
    RUN_TEST(test_a_saved_value_outranks_a_declared_default);
    RUN_TEST(test_a_key_is_kept_in_its_owners_namespace);
    RUN_TEST(test_a_key_without_a_place_is_refused);
    RUN_TEST(test_a_component_setting_round_trips);
    RUN_TEST(test_a_staged_value_is_sent_as_pending);
    RUN_TEST(test_touch_moves_the_revision);
    RUN_TEST(test_a_preset_value_is_taken_up_at_registration);
    RUN_TEST(test_a_preset_is_refused_or_becomes_a_set);
    RUN_TEST(test_a_restore_keeps_a_config_setting);
    RUN_TEST(test_a_share_declaration_leaves_out_what_it_cannot_use);
    RUN_TEST(test_a_share_write_is_refused_where_the_bit_is_missing);
    RUN_TEST(test_backup_and_restore_need_their_bits);
    RUN_TEST(test_a_mask_travels_as_names);
    _exit(UNITY_END());
}
