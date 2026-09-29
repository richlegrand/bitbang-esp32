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
      .get_bool = auto_get, .set_bool = auto_set },
    { .key = "gain", .type = BITBANG_SETTING_INT, .group = "G", .section = "Gain",
      .min = 0, .max = 30, .step = 1, .defval = "8",
      .get_int = gain_get, .set_int = gain_set, .refine = gain_refine },
};

/* -- helpers, so an assertion reads as the claim it is making -- */

static cJSON *req(const char *method, const char *query, const char *body, int *status)
{
    int st = 0;
    char *out = bitbang_settings_handle(method, query, body, body ? strlen(body) : 0,
                                        status ? status : &st);
    TEST_ASSERT_NOT_NULL_MESSAGE(out, "handler returned no body");
    cJSON *j = cJSON_Parse(out);
    free(out);
    TEST_ASSERT_NOT_NULL_MESSAGE(j, "handler returned something that is not JSON");
    return j;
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
    cJSON *d = req("GET", NULL, NULL, NULL);
    TEST_ASSERT_EQUAL_INT(2, cJSON_GetArraySize(cJSON_GetObjectItem(d, "settings")));
    rev_of(d);
    TEST_ASSERT_EQUAL_STRING("Gain", cJSON_GetObjectItem(row_for(d, "gain"), "sec")->valuestring);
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

    s_gain = 3;
    s_auto = true;
    int applied = 0, skipped = 0;
    TEST_ASSERT_EQUAL_INT(ESP_OK, bitbang_settings_import(doc, &applied, &skipped));
    cJSON_Delete(doc);
    TEST_ASSERT_EQUAL_INT(21, s_gain);
    TEST_ASSERT_FALSE(s_auto);
    TEST_ASSERT_EQUAL_INT(0, skipped);
}

void app_main(void)
{
    bitbang_settings_register(TABLE, sizeof(TABLE) / sizeof(TABLE[0]));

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
    _exit(UNITY_END());
}
