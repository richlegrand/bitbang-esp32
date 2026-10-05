/* The device half of settings_store.h: NVS.
 *
 * Namespaces of its own, so a device's settings can be erased without touching
 * the identity keypair, and so a key here cannot collide with one somebody else
 * chose. Which one a key goes in is bb_store_locate's decision, in the portable
 * half: an application's in bb_settings, a component's in bb_<protocol>.
 * nvs_flash_init has already run -- bitbang_init does it unconditionally and
 * before anything that registers a setting. */
#include "settings_store.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "bb_store";

_Static_assert(BB_STORE_KEY_MAX == NVS_KEY_NAME_MAX_SIZE,
               "the portable half checks keys against the wrong limit");
_Static_assert(BB_STORE_KEY_MAX == NVS_NS_NAME_MAX_SIZE,
               "a namespace is built to the key limit, which is no longer "
               "the namespace limit");

bool bb_store_put(const char *key, const char *text)
{
    char ns[BB_STORE_KEY_MAX];
    const char *name;
    if (!bb_store_locate(key, ns, &name)) {
        ESP_LOGW(TAG, "%s: no place to keep it", key);
        return false;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s: nvs_open: %s", key, esp_err_to_name(err));
        return false;
    }

    /* NVS skips this if the value has not changed -- Storage::writeItem compares
     * first and returns, on the reasoning in its own comment that a write "may
     * invoke an erasure of flash". Worth knowing, and not worth relying on: it
     * only helps when the same value is written twice, and a dragged slider
     * sends a different value every time. The coalescing that actually matters
     * is in bitbang_settings.c, which is why this function is allowed to be the
     * blunt thing that it is. */
    err = nvs_set_str(h, name, text);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s: not kept: %s", key, esp_err_to_name(err));
        return false;
    }
    return true;
}

/* -- the clock half -- */

static esp_timer_handle_t s_timer;
static void (*s_fn)(void);

static void fired(void *arg)
{
    (void) arg;
    if (s_fn != NULL) {
        s_fn();
    }
}

bool bb_store_defer(void (*fn)(void), unsigned ms)
{
    s_fn = fn;

    if (s_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = fired,
            .name = "bb_settings_save",
            /* The shared timer task. The work is a handful of flash writes and
             * IDF asks that a callback not block for long, so if this ever
             * shows up as a stutter in something else's timing it wants a task
             * of its own rather than a shorter interval. */
            .dispatch_method = ESP_TIMER_TASK,
        };
        if (esp_timer_create(&args, &s_timer) != ESP_OK) {
            return false;
        }
    }
    /* Stopped and restarted rather than left to run, which is what makes a
     * drag one write at the end instead of one per interval throughout. Not
     * running is not an error here. */
    esp_timer_stop(s_timer);
    return esp_timer_start_once(s_timer, (uint64_t) ms * 1000) == ESP_OK;
}

bool bb_store_get(const char *key, char *buf, size_t n)
{
    char ns[BB_STORE_KEY_MAX];
    const char *name;
    if (!bb_store_locate(key, ns, &name)) {
        return false;
    }

    nvs_handle_t h;
    /* Nothing saved on this device yet is the ordinary first-boot case and not
     * worth a line of log; the caller says so once for the whole table. */
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = n;
    esp_err_t err = nvs_get_str(h, name, buf, &len);
    nvs_close(h);
    return err == ESP_OK;
}
