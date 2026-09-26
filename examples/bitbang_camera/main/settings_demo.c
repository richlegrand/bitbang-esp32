/*
 * A settings table that exercises every type and rendering in the settings
 * vocabulary, so the wire format and the renderer can be tested before the
 * features these stand for exist.
 *
 * Deliberately here and not in the component's builtins. Those are real -- a
 * log level that moves the log level, an identity that is the identity -- and
 * declaring an inert console_backlog beside them would make that false on the
 * first day. These are backed by variables and admit it.
 *
 * What this covers that the builtins do not: int with a range and a slider,
 * bool, str with maxlen, and an action. Those are the four with widget
 * behavior and none of them had any coverage.
 *
 * It also exercises what has no widget at all. The two actions here put the
 * tab back to its declared defaults and round-trip every setting through
 * export and import, which are the only way to try either on hardware
 * without writing code to do it.
 *
 * They live in their own "Demo" tab for the same reason. On screen an inert
 * console_backlog is indistinguishable from a setting that does something, and
 * a slider that cannot affect anything is worse than no slider -- it invites
 * the reasonable question of what it is supposed to change.
 */
#include <string.h>
#include "esp_log.h"
#include "bitbang_settings.h"

static const char *TAG = "settings_demo";

/* -- str with a length cap -- */

static char s_name[32] = "garage-cam";

static const char *name_get(void) { return s_name; }

static esp_err_t name_set(const char *v, char *err, size_t errlen)
{
    /* maxlen is checked by the registry before this runs, so anything left is
     * the device's own rule. The message is the whole guidance a caller gets:
     * there is no pattern in the declaration for a page to have checked. */
    if (v[0] == '\0') {
        snprintf(err, errlen, "a name cannot be empty");
        return ESP_FAIL;
    }
    if (strchr(v, ' ') != NULL) {
        snprintf(err, errlen, "no spaces -- try a dash");
        return ESP_FAIL;
    }
    strlcpy(s_name, v, sizeof(s_name));
    return ESP_OK;
}

/* -- int with a range, rendered as a slider -- */

static long s_backlog = 65536;

static long backlog_get(void) { return s_backlog; }

static esp_err_t backlog_set(long v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    /* Quantizing inside the range rather than rejecting: `step` already told
     * the caller this is coarse, and the reply carries what was actually
     * stored, so nothing is silently different from what the page shows. */
    s_backlog = (v / 4096) * 4096;
    if (s_backlog < 4096) {
        s_backlog = 4096;
    }
    return ESP_OK;
}

/* -- bool -- */

static bool s_console_input;

static bool console_input_get(void) { return s_console_input; }

static esp_err_t console_input_set(bool v, char *err, size_t errlen)
{
    (void) err; (void) errlen;
    s_console_input = v;
    return ESP_OK;
}

/* -- action -- */

/* Emits one line at every level, which makes log_level visibly testable: set
 * the level, press the button, count the lines. Note that debug and verbose
 * will not appear however the runtime level is set -- this example builds with
 * CONFIG_LOG_MAXIMUM_LEVEL at info, so those two were discarded at compile
 * time and no runtime call brings them back. That is worth seeing once. */
static esp_err_t log_test_run(char *err, size_t errlen)
{
    (void) err; (void) errlen;
    ESP_LOGE(TAG, "log test: error");
    ESP_LOGW(TAG, "log test: warn");
    ESP_LOGI(TAG, "log test: info");
    ESP_LOGD(TAG, "log test: debug");
    ESP_LOGV(TAG, "log test: verbose");
    return ESP_OK;
}

/* -- action: puts the three above back, without knowing what they are -- */

/* No defaults of its own. Each key declares one, so this only names which
 * keys belong to this tab and lets the dispatch do the rest: every setter
 * above still runs, which is what keeps a reset from diverging from an
 * ordinary write. */
static esp_err_t reset_run(char *err, size_t errlen)
{
    (void) err; (void) errlen;
    static const char *const MINE[] = { "name", "console_backlog", "console_input" };
    for (size_t i = 0; i < sizeof MINE / sizeof MINE[0]; i++) {
        bitbang_settings_reset(MINE[i]);
    }
    /* Three values on this tab just changed, and this is the only code that
       knows it. Naming the group re-reads that tab alone. */
    bitbang_settings_invalidate("Demo");
    return ESP_OK;
}

/* -- action: the export/import round trip, on real hardware -- */

/* Exports everything, logs it, and feeds it straight back.
 *
 * A no-op when both halves agree, which is exactly the point: the counts say
 * how many keys made the trip, and the logged document is what a backup would
 * hold -- including what is missing from it. Secrets are absent by design,
 * and so is anything readonly, so a skipped count above zero here means a
 * value was refused rather than that something was left out. */
static esp_err_t roundtrip_run(char *err, size_t errlen)
{
    cJSON *doc = bitbang_settings_export();
    if (doc == NULL) {
        snprintf(err, errlen, "out of memory");
        return ESP_FAIL;
    }

    char *text = cJSON_PrintUnformatted(doc);
    ESP_LOGW(TAG, "export: %s", text ? text : "(could not print)");
    cJSON_free(text);

    int applied = 0, skipped = 0;
    bitbang_settings_import(doc, &applied, &skipped);
    cJSON_Delete(doc);

    ESP_LOGW(TAG, "round trip: %d applied, %d skipped", applied, skipped);
    return ESP_OK;
}

/* Groups are tab labels used verbatim. Device and Logging already exist from
 * the builtins, so these merge into those tabs rather than making new ones --
 * which is the other thing worth confirming on a screen.
 *
 * The defaults repeat the initialisers above, which is what a real table
 * wants: what reset goes back to and what the variable starts as are the same
 * claim. Declared as text because a static table cannot hold a parsed value,
 * and read back through the same dispatch as any other write -- so a default
 * outside its own range would be refused rather than quietly applied. */
static const bitbang_setting_t DEMO[] = {
    {
        .key = "name", .type = BITBANG_SETTING_STR, .group = "Demo",
        .name = "Device name", .maxlen = 31, .defval = "garage-cam",
        .get_str = name_get, .set_str = name_set,
    },
    {
        .key = "console_backlog", .type = BITBANG_SETTING_INT, .group = "Demo",
        .name = "Backlog", .unit = "bytes", .render = "slider",
        .min = 4096, .max = 262144, .step = 4096, .defval = "65536",
        .get_int = backlog_get, .set_int = backlog_set,
    },
    {
        .key = "console_input", .type = BITBANG_SETTING_BOOL, .group = "Demo",
        .name = "Allow typing", .defval = "false",
        .get_bool = console_input_get, .set_bool = console_input_set,
    },
    {
        .key = "log_test", .type = BITBANG_SETTING_ACTION, .group = "Demo",
        .name = "Write one log line per level",
        .run = log_test_run,
    },
    {
        .key = "demo_roundtrip", .type = BITBANG_SETTING_ACTION, .group = "Demo",
        .name = "Export every setting and import it back",
        .run = roundtrip_run,
    },
    {
        .key = "demo_reset", .type = BITBANG_SETTING_ACTION, .group = "Demo",
        .name = "Put these back to their defaults",
        .confirm = "Reset the demo settings?",
        .run = reset_run,
    },
};

esp_err_t settings_demo_register(void)
{
    return bitbang_settings_register(DEMO, sizeof(DEMO) / sizeof(DEMO[0]));
}
