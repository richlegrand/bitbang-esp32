# Firmware updates (OTA)

With updates on, the owner link can upload new firmware from the browser,
over the same connection that serves the device's pages. Add `/*ota` to the
owner link to open the update page.

A new image boots **on probation**: if the device resets before the new image
is accepted, the bootloader goes back to the previous image. bitBang accepts
the new image when the device first registers with the signaling server,
which proves the update didn't break the device's network or identity
([Probation and acceptance](#probation-and-acceptance)).

The option is described in [configuration.md](configuration.md#updates), and
the component's header is `bitbang_ota.h`.

## What it costs

Updates are off by default (`CONFIG_BITBANG_OTA`). Off, the device reports
that it can't update itself and refuses uploads. On, they cap the image at one app
slot, need rollback in the bootloader, and cost a few KB of code and under
100 bytes of RAM. bitBang's partition tables have the second slot either
way.

## Partition tables

The repo's `partitions/` has two, both with two app slots:
`ota_8mb.csv` (3 MB slots) and `ota_4mb.csv` (about 1.88 MB slots). Both put
`nvs` at 0x9000 and end with a 128 KB `coredump` partition for crash reports
([console.md](console.md#backtraces-when-the-project-writes-core-dumps)).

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

2. **Use a two-slot table.** If you followed
   [the setup steps](api.md#adding-bitbang-to-a-project), you already have
   one. A project with its own table points at one of bitBang's, with a path
   relative to the project directory, and sets its flash size:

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

7. **Flash once over USB** to write the new table and the first image. After
   that, updates can go through the `/*ota` page.

Accepting a new image, and rolling back one that never comes online, is
bitBang's job ([below](#probation-and-acceptance)). `examples/camera` does
all of this; see its `sdkconfig.defaults` and `main/camera_main.c`.

## Probation and acceptance

An image written by an update boots in ESP-IDF's
`ESP_OTA_IMG_PENDING_VERIFY` state, which is what "on probation" means here.
If the device resets before the image is accepted, the bootloader boots the
previous image. bitBang handles both halves of that for every app, accepting
a good image and making sure a bad one gets rolled back:

- **bitBang accepts the image the first time the device registers** with the
  signaling server, by calling `bitbang_ota_accept()`. Registering exercises everything an update could break: Wi-Fi,
  TLS, the identity in NVS. Later registrations are reconnects, and do
  nothing.
- **bitBang gives up after 10 minutes.** If the running image is on
  probation, `bitbang_init` calls `bitbang_ota_watch_probation()`, which arms
  a one-shot timer that restarts the device unless the
  image registers first. An image that runs but can't be reached never
  resets on its own; the restart is what lets the bootloader roll it back.
  Registering takes seconds; the long deadline keeps a network outage from
  reverting a good image.
- **It can't loop.** The image the bootloader falls back to was already
  accepted, so if the network is really down, it keeps running.
- **An image flashed over USB is never on probation,** so there's nothing to
  accept and no timer.

Acceptance doesn't depend on `CONFIG_BITBANG_OTA`: an image that arrived by
update is on probation even if it was built with updates off, and bitBang
still accepts it.

### Your own test

If registering isn't enough proof for your app (a sensor that must answer,
say), set the `bitbang_config_t` field `own_acceptance`. bitBang then calls
neither function, and the app calls both itself:

```c
void bitbang_ota_watch_probation(void);
bool bitbang_ota_accept(void);
```

- `bitbang_ota_watch_probation` arms the 10-minute restart if the running
  image is on probation. Call it early, before anything that could hang.
- `bitbang_ota_accept` accepts the running image if it's on probation, and
  stops the restart. It returns true if it accepted an image just now.

For example:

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

Both functions do nothing for an image that isn't on probation, such as one
flashed over USB, and both are safe to call more than once.

## Who can update

Only the owner link. Both reading the status and uploading need the owner's
access; a share link gets 403 ("the owner link can do that, this one
can't"), and the update page tells that browser updates are for the owner
link. Treat
the owner link, and anything that shows it (the serial log, its QR code), as
access to the device's firmware.

The update page talks to the device through the endpoint `/__bitbang/ota`,
[a reserved path](api.md#reserved-paths). Your app's server never sees
requests for it and can't shadow it.

## The update page

Add `/*ota` to the owner link to open the update page:

```
https://<server>/<uid>#<code>/*ota
```

The page is part of the `bitbang_ota` component and is served by the device,
so it is the version built into the running firmware.

- **What is running**, from the endpoint's GET: version, project, build time, ESP-IDF
  version, slot, and the probation state ("confirmed", "on probation", or
  "not from an update" after a USB flash).
- **No upload area** when the device reports no slot to update into, or
  answers 404 (firmware without the endpoint). Either way, the device needs
  one USB flash of a build with updates on.
- **Checking the file.** The page reads the `.bin` header before sending
  anything, and refuses a file that isn't an ESP image or has no app
  descriptor, an image built for another chip, or one larger than the slot.
  Which project or version it is isn't checked: it's normal to move a
  board to another program, or back to an older version.
- **Afterwards**, the page polls every 3 seconds for up to 12 minutes, long
  enough to see a rollback, and keeps waiting across bitBang's reload of the
  page when the device comes back. It reports success, a rollback (same slot
  and version as before), or an image still on probation on two polls in a
  row. That last one has registered but
  wasn't accepted, and the next reset reverts it: an app with
  `own_acceptance` set that never called `bitbang_ota_accept()`, or firmware
  from before bitBang accepted updates itself.

## The endpoint

`/__bitbang/ota` takes GET and POST; other methods get 405.

**GET** returns what is running:

```json
{"running":"ota_1","state":"pending-verify","target":"ota_0",
 "target_size":3145728,"chip_id":9,"version":"...","project":"camera",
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

**POST** takes the raw `.bin` as the body. The device checks the image magic
before erasing anything, so a wrong file leaves both slots intact, writes
the image as it arrives (never holding it all in memory), validates it, and
replies `{"ok":true,"bytes":N,"partition":"ota_0","next":"rebooting"}`. It
restarts into the new image 1.5 seconds later.

The device doesn't check which project the image is, any more than the page
does.

## Standing down during an upload

Writing flash stalls every task running from flash, and the upload shares
one connection with everything else the device sends, so an upload and a
stream starve each other. An app that streams should poll
`bitbang_ota_active()`, which is true while an upload is in progress, and
pause while it is:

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

- The image registers and is accepted (by bitBang, or by the app with
  `own_acceptance`): done.
- The image never registers: the 10-minute restart
  (`bitbang_ota_watch_probation`) restarts the device, and the bootloader
  boots the previous image.
- The image resets before it's accepted, by crashing for example: the
  bootloader boots the previous image.
- The image registers but the app never accepts it: it runs until the next
  reset, then the bootloader reverts it. The update page reports this.

## API

The public part of `bitbang_ota.h`. Most apps need only
`bitbang_ota_active()`.

| Name | What it is |
|---|---|
| `BITBANG_OTA_PATH` | `"/__bitbang/ota"` |
| `bool bitbang_ota_active(void)` | True from the start of an upload until it fails; on success, until the restart. Safe to poll from any task. |
| `char *bitbang_ota_status_json(void)` | The endpoint's GET reply, as a JSON string. The caller frees it. NULL if out of memory. |
| `void bitbang_ota_watch_probation(void)` | Arms the 10-minute restart ([Your own test](#your-own-test)). |
| `bool bitbang_ota_accept(void)` | Accepts the running image ([Your own test](#your-own-test)). |

The rest of the header (`bitbang_ota_begin`, `_feed`, `_commit` and so on) is
internal, called by the HTTP bridge for a POST.
