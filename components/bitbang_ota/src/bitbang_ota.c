/*
 * See bitbang_ota.h for what this owns and what it deliberately does not.
 */
#include <stdarg.h>
#include <string.h>
#include <stdio.h>

#include "bitbang_ota.h"

#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "sdkconfig.h"

/* Without rollback the bootloader never boots an update on probation, so an
 * image that cannot reach the network is never undone -- and nothing looks
 * wrong: the code that would undo it is all present and reads correctly. */
#if CONFIG_BITBANG_OTA && !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#error "CONFIG_BITBANG_OTA needs CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y, or a bad update is never rolled back."
#endif

static const char *TAG = "bitbang_ota";

/* Where an update would go: the inactive slot, or nowhere when updates are off
 * in this build. Off looks to the page exactly like a one-slot table. */
static const esp_partition_t *next_slot(void)
{
#if CONFIG_BITBANG_OTA
    return esp_ota_get_next_update_partition(NULL);
#else
    return NULL;
#endif
}

/* volatile because producers poll it from their own tasks. A torn read is
 * not possible on a bool here, and the worst a stale one costs is one frame
 * sent or skipped at the edge of an update. */
static volatile bool s_active;

/* Guards claiming s_active in begin: uploads arrive on whichever worker task
 * took the stream, so two can begin at once. */
static portMUX_TYPE s_claim = portMUX_INITIALIZER_UNLOCKED;

static esp_ota_handle_t       s_handle;
/* Between begin and commit or cancel. s_target outlives the session for the
 * reply, so it can't be what says whether one is open. */
static bool                   s_open;
static const esp_partition_t *s_target;
static size_t                 s_written;
/* Whether esp_ota_begin has run. Distinct from a session being open: the
 * slot is not erased until the first byte proves the stream is an image. */
static bool                   s_erased;

bool bitbang_ota_active(void)
{
    return s_active;
}

static const char *state_name(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending-verify";
    case ESP_OTA_IMG_VALID:          return "valid";
    case ESP_OTA_IMG_INVALID:        return "invalid";
    case ESP_OTA_IMG_ABORTED:        return "aborted";
    default:                         return "undefined";
    }
}

/* -- probation and acceptance (bitbang_ota.h) --
 *
 * Not tied to CONFIG_BITBANG_OTA: an image that arrived by update is on
 * probation whatever it was built with, and a build with updates off still
 * has to accept itself, or the next reset puts the previous image back. */

/* How long an image on probation gets to register before it's treated as a
 * bad update. Registering takes seconds; the slack is because a device can't
 * tell "this update broke the network" from "the network is down right now",
 * and ten minutes is past any outage worth waiting out. Erring long is the
 * right way round: reverting a good image costs one more upload, keeping a
 * bad one costs a trip to the device with a USB cable. It can't loop, either:
 * the image the bootloader falls back to is already accepted, so if the
 * network really is down, that one keeps running. */
#define PROBATION_LIMIT_US (10 * 60 * 1000000LL)

static esp_timer_handle_t s_probation;

static const esp_partition_t *on_probation(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running == NULL || esp_ota_get_state_partition(running, &state) != ESP_OK
            || state != ESP_OTA_IMG_PENDING_VERIFY) {
        return NULL;            /* flashed over USB, or already accepted */
    }
    return running;
}

/* Reached only while still unaccepted. The restart is the whole mechanism:
 * rollback happens in the bootloader, and an image that keeps running but
 * can't be reached never resets on its own. */
static void probation_expired(void *arg)
{
    (void) arg;
    ESP_LOGE(TAG, "on probation and never registered; restarting to roll back");
    esp_restart();
}

void bitbang_ota_watch_probation(void)
{
    const esp_partition_t *running = on_probation();
    if (running == NULL || s_probation != NULL) {
        return;
    }
    const esp_timer_create_args_t args = { .callback = probation_expired, .name = "probation" };
    if (esp_timer_create(&args, &s_probation) != ESP_OK) {
        /* It can still be accepted; what's lost is the rollback if it never is. */
        ESP_LOGE(TAG, "no probation timer; this image won't roll itself back");
        return;
    }
    esp_timer_start_once(s_probation, PROBATION_LIMIT_US);
    ESP_LOGW(TAG, "%s is on probation, %d minutes to register", running->label,
             (int) (PROBATION_LIMIT_US / 60000000LL));
}

bool bitbang_ota_accept(void)
{
    if (s_probation != NULL) {
        esp_timer_stop(s_probation);
    }
    const esp_partition_t *running = on_probation();
    if (running == NULL) {
        return false;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) {
        ESP_LOGE(TAG, "could not accept this image; it will roll back on reset");
        return false;
    }
    ESP_LOGI(TAG, "update accepted: %s is now the boot partition", running->label);
    return true;
}

char *bitbang_ota_status_json(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *target = next_slot();
    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return NULL;
    }

    if (running != NULL) {
        esp_ota_img_states_t st;
        cJSON_AddStringToObject(o, "running", running->label);
        if (esp_ota_get_state_partition(running, &st) == ESP_OK) {
            cJSON_AddStringToObject(o, "state", state_name(st));
        }
    }

    /* Absent when the table has one app slot, or updates are off. See the
     * header. */
    if (target != NULL) {
        cJSON_AddStringToObject(o, "target", target->label);
        cJSON_AddNumberToObject(o, "target_size", (double) target->size);
    }

    /* The chip, as the number an image's header carries (esp_chip_id_t), so
     * the page can refuse an image built for another chip before sending it
     * rather than after: ESP-IDF's own check comes at the end, once the whole
     * image is on the device. */
    cJSON_AddNumberToObject(o, "chip_id", CONFIG_IDF_FIRMWARE_CHIP_ID);

    /* Whether this build can take an update at all: with "target" absent,
     * it tells the page a one-slot table from updates switched off in the
     * build, which want different fixes. */
#if CONFIG_BITBANG_OTA
    cJSON_AddBoolToObject(o, "updates", true);
#else
    cJSON_AddBoolToObject(o, "updates", false);
#endif

    if (app != NULL) {
        char sha[sizeof(app->app_elf_sha256) * 2 + 1];
        for (size_t i = 0; i < sizeof(app->app_elf_sha256); i++) {
            snprintf(sha + i * 2, 3, "%02x", app->app_elf_sha256[i]);
        }
        cJSON_AddStringToObject(o, "version", app->version);
        cJSON_AddStringToObject(o, "project", app->project_name);
        cJSON_AddStringToObject(o, "date", app->date);
        cJSON_AddStringToObject(o, "time", app->time);
        cJSON_AddStringToObject(o, "idf", app->idf_ver);
        cJSON_AddStringToObject(o, "sha256", sha);
    }

    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return body;
}

static void say(char *err, size_t errlen, const char *fmt, ...)
{
    if (err == NULL || errlen == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

esp_err_t bitbang_ota_begin(char *err, size_t errlen)
{
#if !CONFIG_BITBANG_OTA
    say(err, errlen, "updates are off in this build (CONFIG_BITBANG_OTA)");
    return ESP_ERR_NOT_SUPPORTED;
#endif

    /* One upload at a time. A second used to cancel the first and then share
     * its handle, so both wrote into one slot. Refused too after a commit,
     * while the device waits to restart into it. Raised before the first
     * byte is read rather than at the first write, so anything standing down
     * has done so by the time flash is programmed. */
    taskENTER_CRITICAL(&s_claim);
    bool busy = s_active;
    s_active = true;
    taskEXIT_CRITICAL(&s_claim);
    if (busy) {
        say(err, errlen, "another update is already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    const esp_partition_t *target = next_slot();
    if (target == NULL) {
        /* A single-slot partition table. Worth saying plainly: the fix is a
         * table with two app slots, not a retry. */
        s_active = false;
        say(err, errlen, "no OTA partition; this build cannot update itself");
        return ESP_ERR_NOT_SUPPORTED;
    }

    s_target = target;
    s_written = 0;
    s_erased = false;
    s_open = true;
    return ESP_OK;
}

esp_err_t bitbang_ota_feed(const void *data, size_t len, char *err, size_t errlen)
{
    if (!s_open) {
        say(err, errlen, "no update in progress");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_erased) {
        /* The magic byte is the first thing in an esp_image_header_t, and
         * checking it here is what keeps a mistaken upload from costing the
         * fallback image. */
        if (len < 1 || ((const uint8_t *) data)[0] != ESP_IMAGE_HEADER_MAGIC) {
            say(err, errlen, "not a firmware image");
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t e = esp_ota_begin(s_target, OTA_WITH_SEQUENTIAL_WRITES, &s_handle);
        if (e != ESP_OK) {
            say(err, errlen, "could not open %s", s_target->label);
            return e;
        }
        s_erased = true;
        ESP_LOGI(TAG, "writing to %s", s_target->label);
    }

    esp_err_t e = esp_ota_write(s_handle, data, len);
    if (e != ESP_OK) {
        say(err, errlen, "write failed at %u bytes", (unsigned) s_written);
        return e;
    }
    s_written += len;
    return ESP_OK;
}

esp_err_t bitbang_ota_commit(char *err, size_t errlen)
{
    if (!s_open) {
        say(err, errlen, "no update in progress");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_erased) {
        say(err, errlen, "empty image");
        bitbang_ota_cancel();
        return ESP_ERR_INVALID_SIZE;
    }

    /* Validates the image just written, checksum included, so a truncated
     * upload is refused here rather than at the next boot. */
    esp_err_t e = esp_ota_end(s_handle);
    s_erased = false;
    s_open = false;
    if (e != ESP_OK) {
        say(err, errlen, "image is not valid (%s)", esp_err_to_name(e));
        s_active = false;
        return e;
    }

    e = esp_ota_set_boot_partition(s_target);
    if (e != ESP_OK) {
        say(err, errlen, "could not select %s", s_target->label);
        s_active = false;
        return e;
    }

    /* Left true on success. The caller restarts, and nothing should resume
     * in the window before it does. */
    ESP_LOGW(TAG, "%u bytes accepted, %s selected for the next boot",
             (unsigned) s_written, s_target->label);
    return ESP_OK;
}

void bitbang_ota_cancel(void)
{
    /* Nothing open: in particular, not a committed update waiting for its
     * restart, which s_active must keep holding off. */
    if (!s_open) {
        return;
    }
    if (s_erased) {
        esp_ota_abort(s_handle);
        s_erased = false;
    }
    /* s_written and s_target keep their values, so a caller can still name
     * the slot and the byte count in its reply. Cleared at the next begin. */
    s_open = false;
    s_active = false;
}

size_t bitbang_ota_written(void)
{
    return s_written;
}

const char *bitbang_ota_partition(void)
{
    return s_target != NULL ? s_target->label : "";
}
