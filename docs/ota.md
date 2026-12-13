# Firmware updates (OTA)

With updates on, the owner link can upload new firmware from the browser,
over the same connection that serves the device's pages. The new image boots
on probation, and the bootloader puts the previous one back if your app
doesn't accept it.

The option is described in [configuration.md](configuration.md#updates), and
the component's header is `bitbang_ota.h`.

## What it costs

Updates are off by default (`CONFIG_BITBANG_OTA`). Off, the device reports
that it can't update itself and refuses uploads. On, they cost a second app
slot (3 MB on an 8 MB part), which caps image size at one slot, plus a few
KB of code and under 100 bytes of RAM. They also need rollback in the
bootloader.

## Partition tables

The repo root has two:

| Table | Flash | Slots |
|---|---|---|
| `partitions/ota_8mb.csv` | 8 MB | `ota_0` at 0x20000, `ota_1` at 0x320000, 0x300000 (3 MB) each |
| `partitions/ota_4mb.csv` | 4 MB | `ota_0` at 0x20000, `ota_1` at 0x200000, 0x1E0000 (about 1.88 MB) each |

Both start with `nvs` at 0x9000 (0x15000, 84 KB) and `otadata` at 0x1E000
(0x2000), end the slots with a 128 KB `coredump` partition for crash reports
([console.md](console.md#backtraces-when-the-project-writes-core-dumps)), and
have no `phy_init`, which nothing reads unless
`CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION` is set.

- **nvs** is where it is in every bitBang example's single-slot table. The
  device's identity, and so its URL, lives there. If you write your own
  table, keep nvs where your devices already have it, or the update that
  changes the table gives each device a new identity.
- **The 8 MB table** leaves about 1.8 MB unallocated, for an app that wants a
  filesystem.
- **The 4 MB table** has no space to spare. The camera example's image, about
  1.8 MB, leaves about 150 KB in a slot. Check your image against the slot
  before shipping: a device whose next image doesn't fit can only be updated
  over USB.

## Enable updates in your app

1. **Turn updates on** in `sdkconfig.defaults`:

    ```
    CONFIG_BITBANG_OTA=y
    ```

2. **Use a two-slot table**, with a path relative to your project directory,
   and set your flash size:

    ```
    CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y
    CONFIG_PARTITION_TABLE_CUSTOM=y
    CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="path/to/bitbang-esp32/partitions/ota_8mb.csv"
    ```

3. **Turn on rollback.** Without it the build stops with an `#error`:

    ```
    CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
    ```

4. **Add the components.** Add `bitbang_ota`, `app_update` and `esp_timer` to
   `REQUIRES` in `main/CMakeLists.txt`, for `bitbang_ota_active()`,
   `esp_ota_ops.h` and the probation timer.

5. **Accept new images**, as described in the next section. The library
   doesn't do this for you.

6. **Pause streaming during an upload** if your app streams
   ([below](#standing-down-during-an-upload)).

7. **Check the image size.** Compare `build/<project>.bin` with the slot
   size, leaving room for later images.

8. **Flash once over USB** to write the new table and the first image. After
   that, updates can go through the `/*ota` page.

`examples/camera` does all of this; see its `sdkconfig.defaults` and
`main/camera_main.c`.

## Probation and acceptance

An image written by an update boots in `ESP_OTA_IMG_PENDING_VERIFY`. If it
resets before calling `esp_ota_mark_app_valid_cancel_rollback()`, the
bootloader boots the previous image. Your app has to decide two things:

- **When to accept.** Accept too early, at the end of `app_main` for example,
  and an image that can no longer reach the network is kept. Recovering that
  device takes a USB cable.
- **When to give up.** An image that runs but can't be reached never resets
  on its own, so nothing rolls it back unless your app restarts the device.

The camera example handles both:

- It accepts the image the first time `on_state` reports
  `BITBANG_STATE_CONNECTED`. Registering with the server exercises
  everything an update could break: Wi-Fi, TLS, the identity in nvs. Later
  registrations are reconnects and are ignored.
- Early in `app_main`, if the running image is on probation, it arms a
  10-minute one-shot timer that restarts the device. Registering normally
  takes seconds; the long deadline keeps a network outage from reverting a
  good image.
- This can't loop. The image the bootloader falls back to is already valid,
  so if the network is really down, it keeps running.
- An image flashed over USB is never on probation, so no timer is armed and
  there's nothing to accept.

The camera's code, without logging:

```c
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "bitbang.h"

#define PROBATION_LIMIT_US (10 * 60 * 1000000LL)

static esp_timer_handle_t s_probation_timer;

static bool on_probation(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    return running != NULL
        && esp_ota_get_state_partition(running, &state) == ESP_OK
        && state == ESP_OTA_IMG_PENDING_VERIFY;
}

static void probation_expired(void *arg)
{
    esp_restart();      /* the reset is what lets the bootloader roll back */
}

/* Early in app_main, before anything that could hang. */
static void watch_probation(void)
{
    if (!on_probation()) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = probation_expired,
        .name = "probation",
    };
    if (esp_timer_create(&args, &s_probation_timer) == ESP_OK) {
        esp_timer_start_once(s_probation_timer, PROBATION_LIMIT_US);
    }
}

/* On the first registration, and nowhere earlier. */
static void mark_running_image_valid(void)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    if (s_probation_timer != NULL) {
        esp_timer_stop(s_probation_timer);
    }
    if (on_probation()) {
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

static void on_state(bitbang_state_t state, void *user)
{
    if (state == BITBANG_STATE_CONNECTED) {
        mark_running_image_valid();
    }
}

void app_main(void)
{
    /* ... nvs init ... */
    watch_probation();

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));
    /* ... your server, then bitbang_start ... */
}
```

## Who can update

Only the owner link. Both reading the status and uploading need the owner's
access; a share link gets 403 ("the owner link can do that, this one
can't"), and the update page tells it updates are for the owner link. Treat
the owner link, and anything that shows it (the serial log, its QR code), as
access to the device's firmware.

The endpoint is `/__bitbang/ota`, a reserved path. Your app's server never
sees requests for it and can't shadow it.

## The update page

`/*ota` after the owner code opens it:

```
https://<server>/<uid>#<code>/*ota
```

The page is part of the `bitbang_ota` component and is served by the device,
so it is the version built into the running firmware.

- **What is running**, from GET: version, project, build time, ESP-IDF
  version, slot, and the probation state ("confirmed", "on probation", or
  "not from an update" after a USB flash).
- **No upload area** when the device reports no target slot, or answers 404
  (firmware without the endpoint). Either way it needs one USB flash.
- **Checking the file.** The page reads the `.bin` header first and refuses
  a file that isn't an ESP image or has no app descriptor. An image larger
  than the slot can't be installed, and one from a different project needs
  "Install anyway". The camera's project name carries its board
  (`camera-esp32s3-eye`), so an image for another board counts as a
  different project.
- **Afterwards**, the page polls every 3 seconds for up to 3 minutes. It
  reports success, a rollback (same slot and version as before), or an image
  still on probation on two polls in a row. That last one has registered but
  doesn't accept itself, and the next reset reverts it: this is what a
  missing acceptance step looks like.

## The endpoint

`/__bitbang/ota` takes GET and POST; other methods get 405.

**GET** returns what is running:

```json
{"running":"ota_1","state":"pending-verify","target":"ota_0",
 "target_size":3145728,"version":"...","project":"camera",
 "date":"...","time":"...","idf":"v5.5.5","sha256":"..."}
```

- `state` is `new`, `pending-verify`, `valid`, `invalid`, `aborted` or
  `undefined`.
- `target` and `target_size` are absent when the table has one app slot or
  `CONFIG_BITBANG_OTA` is off: the build can't update itself.
- The rest is from the app descriptor. `sha256` is the ELF hash, as 64 hex
  digits.

**POST** takes the raw image as the body. The device:

1. Opens the inactive slot (`bitbang_ota_begin`) and raises
   `bitbang_ota_active()`. Nothing is erased yet.
2. Checks that the first byte is the ESP image magic, and only then erases
   the slot. A wrong file leaves both slots intact.
3. Writes the body to flash as it arrives, never holding the whole image in
   memory.
4. Validates the image, checksum included (`bitbang_ota_commit`), and selects
   it for the next boot.
5. Replies 200 with `{"ok":true,"bytes":N,"partition":"ota_0","next":"rebooting"}`,
   waits 1.5 seconds for the reply to reach the browser, and restarts.
   `bitbang_ota_active()` stays true until the restart.

The device doesn't compare project names; that warning is the page's.

## Standing down during an upload

Writing flash stalls every task running from flash, and the upload shares
one SCTP association with everything else the device sends, so an upload and
a stream starve each other. An app that streams should poll
`bitbang_ota_active()` and pause while it is true:

```c
#include "bitbang_ota.h"

for (;;) {
    if (bitbang_ota_active()) {
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
    }
    /* capture and send */
}
```

The camera's video task (`camera_server.c`) checks before taking a frame
buffer, and silences the driver's `cam_hal` log tag while paused, since the
driver keeps capturing and logs each truncated frame. Its audio task
(`audio_stream.c`) drops frames. Uploads are still slower while a viewer is
connected.

## Failures

A failure before the restart abandons the partly written slot, sets
`bitbang_ota_active()` back to false, and leaves the running image in place.

| What went wrong | Status | Error |
|---|---|---|
| Not the owner link | 403 | `bitbang: the owner link can do that, this one can't` |
| Updates off in this build | 501 | `bitbang: updates are off in this build (CONFIG_BITBANG_OTA)` |
| One app slot in the table | 501 | `bitbang: no OTA partition; this build cannot update itself` |
| No request body | 400 | `bitbang: no image in the request` |
| Body with no bytes | 400 | `empty image` |
| First byte isn't the image magic | 400 | `not a firmware image` |
| Slot couldn't be opened | 400 | `could not open <slot>` |
| Flash write failed | 400 | `write failed at N bytes` |
| No data for 30 seconds | 400 | `timed out after N bytes` |
| Image fails validation | 400 | `image is not valid (<IDF error>)` |
| Slot couldn't be selected | 400 | `could not select <slot>` |

The 403, 501 and first 400 are plain text. The rest are JSON,
`{"ok":false,"bytes":N,"partition":"...","error":"..."}`, and the device logs
the same error.

After the restart, probation takes over:

- The image registers and the app accepts it: done.
- The image never registers: the app's deadline restarts the device, and the
  bootloader boots the previous image.
- The image resets before it's accepted, by crashing for example: the
  bootloader boots the previous image.
- The image registers but the app never accepts it: it runs until the next
  reset, then the bootloader reverts it. The update page reports this.

## API

`bitbang_ota.h`. Most apps need only `bitbang_ota_active()`.

| | |
|---|---|
| `BITBANG_OTA_PATH` | `"/__bitbang/ota"` |
| `bool bitbang_ota_active(void)` | True from the start of an upload until it fails; on success, until the restart. Safe to poll from any task. |
| `char *bitbang_ota_status_json(void)` | The GET reply. The caller frees it. NULL if out of memory. |

The rest are internal, called by the HTTP bridge for a POST:

| | |
|---|---|
| `esp_err_t bitbang_ota_begin(char *err, size_t errlen)` | Opens the inactive slot without erasing it. `ESP_ERR_NOT_SUPPORTED` with one app slot or updates off. |
| `esp_err_t bitbang_ota_feed(const void *data, size_t len, char *err, size_t errlen)` | The next piece, in order. The first call checks the image magic before erasing. |
| `esp_err_t bitbang_ota_commit(char *err, size_t errlen)` | Validates and selects for the next boot. Ends the session either way. Doesn't restart. |
| `void bitbang_ota_cancel(void)` | Ends the session without selecting anything. Safe with no session open. |
| `size_t bitbang_ota_written(void)` | Bytes fed. Kept after the session ends, until the next begin. |
| `const char *bitbang_ota_partition(void)` | The target slot's label, likewise. |

There is one session at a time, since there is one inactive slot.
