/*
 * Writing a firmware image to the inactive slot, and saying what is running.
 *
 * This was inside bitbang_httpd, which is where the code happened to land
 * rather than where it belongs: an application's capture loop had to include
 * bitbang_httpd.h to read a bool about firmware, and a build with no use for
 * updates had nothing to switch off.
 *
 * What stays on the HTTP side is the request body and the response. This
 * side knows about partitions, image headers and flash, and nothing about
 * either.
 *
 * A singleton, because there is one inactive slot. That is the hardware's
 * constraint rather than this module's simplification.
 */
#ifndef BITBANG_OTA_H
#define BITBANG_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The path this answers on. Everything under /__bitbang/ belongs to BitBang;
 * every other path goes to the application untouched. */
#define BITBANG_OTA_PATH "/__bitbang/ota"

/* True from before the first byte is read until the update fails.
 *
 * An update arrives from outside, so nothing in the application knows one is
 * happening unless it asks. That matters because a firmware write is
 * disruptive twice over: programming flash stops every task running from it
 * for the duration, and the image shares one SCTP association with whatever
 * else the device is sending, where the two starve each other. Measured on
 * the camera example, an upload competing with video ran at 33 KB/s on a link
 * doing 258 KB/s of video a moment earlier.
 *
 * An application that streams should stand down while this is true. A poll
 * rather than a callback: the caller is a loop already, and a flag cannot be
 * missed the way a notification can.
 *
 * A successful update restarts the device, so this never goes back to false
 * on the path that matters -- nothing should resume in the window before the
 * restart. */
bool bitbang_ota_active(void);

/* What is running and where an update would go, as a JSON object. The caller
 * frees it. NULL if there was no memory for it.
 *
 * "target" is absent when the partition table has one app slot or
 * CONFIG_BITBANG_OTA is off, which a page should read as "this build cannot
 * update itself" rather than offering an upload that cannot succeed;
 * "updates" says which of the two it is. */
char *bitbang_ota_status_json(void);

/* -- probation and acceptance --
 *
 * An image written by an update boots on probation, and the bootloader puts
 * the previous one back at the next reset unless the running image is
 * accepted. bitbang_init and bitbang_start do both of these for every app,
 * unless bitbang_config_t's own_acceptance is set (docs/ota.md, *Probation
 * and acceptance*):
 *
 * - bitbang_ota_watch_probation, at bitbang_init: if the running image is on
 *   probation, restart in 10 minutes, so an image that runs but can never be
 *   reached rolls itself back. Accepting stops it.
 * - bitbang_ota_accept, the first time the device registers with the server:
 *   registering proves what an update could have broken (Wi-Fi, TLS, the
 *   identity) still works.
 *
 * An app with its own test (a sensor answering, say) sets own_acceptance and
 * calls these itself. Both do nothing for an image that isn't on probation,
 * such as one flashed over USB, and are safe to call more than once. */
void bitbang_ota_watch_probation(void);

/* Accept the running image if it is on probation, and stop the probation
 * restart. True if an image was accepted just now. */
bool bitbang_ota_accept(void);

/* -- the update session. Internal: called by bitbang_httpd for an upload to
 * BITBANG_OTA_PATH. A sketch does not call these. -- */

/* Open the inactive slot. Nothing is erased yet -- see bitbang_ota_feed.
 * ESP_ERR_NOT_SUPPORTED when the table has no second app slot or
 * CONFIG_BITBANG_OTA is off; ESP_ERR_INVALID_STATE while another upload is
 * open, or after a commit while the device waits to restart. */
esp_err_t bitbang_ota_begin(char *err, size_t errlen);

/* The next piece of the image, in order.
 *
 * The first call checks the image header before anything is erased, because
 * esp_ota_begin wipes the inactive slot and beginning on a stream that turns
 * out to be a JPEG costs the fallback image for nothing. */
esp_err_t bitbang_ota_feed(const void *data, size_t len, char *err, size_t errlen);

/* Validate what was written, checksum included, and select it for the next
 * boot. A truncated upload is refused here rather than at the next boot.
 *
 * Ends the session either way, so no cancel is needed afterwards. The caller
 * restarts when it is ready -- this does not, since only the caller knows
 * whether a reply still has to reach anyone. */
esp_err_t bitbang_ota_commit(char *err, size_t errlen);

/* End the session without selecting anything. Safe with no session open,
 * when it does nothing. */
void bitbang_ota_cancel(void);

/* Bytes fed so far, and the slot they are going to. Valid until the session
 * ends, and useful in the reply after it does -- both keep their values
 * until the next begin. */
size_t      bitbang_ota_written(void);
const char *bitbang_ota_partition(void);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_OTA_H */
