# Firmware updates (OTA)

With updates on, the owner link can upload new firmware from the browser,
over the same connection that serves the device's pages. The new image boots
on probation, and the bootloader puts the previous one back unless it comes
online: bitBang accepts it when it first registers with the server.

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

4. **Add the component.** Add `bitbang_ota` to `REQUIRES` in
   `main/CMakeLists.txt` if your app calls `bitbang_ota_active()`.

5. **Pause streaming during an upload** if your app streams
   ([below](#standing-down-during-an-upload)).

6. **Check the image size.** Compare `build/<project>.bin` with the slot
   size, leaving room for later images.

Accepting a new image, and rolling back one that never comes online, is
bitBang's job ([below](#probation-and-acceptance)).

8. **Flash once over USB** to write the new table and the first image. After
   that, updates can go through the `/*ota` page.

`examples/camera` does all of this; see its `sdkconfig.defaults` and
`main/camera_main.c`.

## Probation and acceptance

An image written by an update boots in `ESP_OTA_IMG_PENDING_VERIFY`. If it
resets before it's accepted, the bootloader boots the previous image.
bitBang handles both sides of that for every app:

- **It accepts the image the first time the device registers** with the
  server. Registering exercises everything an update could break: Wi-Fi,
  TLS, the identity in NVS. Later registrations are reconnects, and do
  nothing.
- **It gives up after 10 minutes.** If the running image is on probation,
  `bitbang_init` arms a one-shot timer that restarts the device unless the
  image registers first. An image that runs but can't be reached never
  resets on its own; the restart is what lets the bootloader roll it back.
  Registering takes seconds; the long deadline keeps a network outage from
  reverting a good image.
- **It can't loop.** The image the bootloader falls back to is already
  accepted, so if the network is really down, it keeps running.
- **An image flashed over USB is never on probation,** so there's nothing to
  accept and no timer.

Acceptance doesn't depend on `CONFIG_BITBANG_OTA`: an image that arrived by
update is on probation even if it was built with updates off, and bitBang
still accepts it.

### Your own test

If registering isn't enough proof for your app (a sensor that must answer,
say), set `own_acceptance` and do both yourself:

```c
#include "bitbang.h"
#include "bitbang_ota.h"

void app_main(void)
{
    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.own_acceptance = true;
    bitbang_ota_watch_probation();      /* early, before anything that could hang */
    ESP_ERROR_CHECK(bitbang_init(&cfg));
    /* ... */
    if (sensor_answers()) {
        bitbang_ota_accept();           /* also stops the 10-minute restart */
    }
}
```

Both do nothing for an image that isn't on probation, and are safe to call
more than once.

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
- **Checking the file.** The page reads the `.bin` header before sending
  anything, and refuses a file that isn't an ESP image or has no app
  descriptor, an image built for another chip, or one larger than the slot.
  Which project or version it is isn't checked: it's normal to move a
  board to another program, or back to an older version.
- **Afterwards**, the page polls every 3 seconds for up to 3 minutes. It
  reports success, a rollback (same slot and version as before), or an image
  still on probation on two polls in a row. That last one has registered but
  wasn't accepted, and the next reset reverts it: an app with
  `own_acceptance` set that never called `bitbang_ota_accept()`, or firmware
  from before bitBang accepted updates itself.

## The endpoint

`/__bitbang/ota` takes GET and POST; other methods get 405.

**GET** returns what is running:

```json
{"running":"ota_1","state":"pending-verify","target":"ota_0",
 "target_size":3145728,"chip_id":9,"version":"...","project":"camera-esp32s3-eye",
 "date":"...","time":"...","idf":"v5.5.5","sha256":"..."}
```

- `state` is `new`, `pending-verify`, `valid`, `invalid`, `aborted` or
  `undefined`.
- `target` and `target_size` are absent when the table has one app slot or
  `CONFIG_BITBANG_OTA` is off: the build can't update itself.
- `chip_id` is the chip, as the number an image's header carries
  (`esp_chip_id_t`: 0 is the ESP32, 9 the ESP32-S3).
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
