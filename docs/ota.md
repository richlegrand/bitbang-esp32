# Firmware updates over BitBang (OTA)

A device built with BitBang can take new firmware from a browser, over the
same connection that serves its pages. Nobody needs USB access or to be on
the device's network. This guide covers what turning updates on costs, how
to set up a build for it, what the device does during an upload, and the
part your app has to do itself: accepting a new image only once it has
proved it can still be reached.

Related guides: [api.md](api.md) for the library's setup calls,
[streams.md](streams.md) for streams, [settings.md](settings.md) for the
settings page, and [console.md](console.md) for the device log.

## What it costs

Updates are off by default (`CONFIG_BITBANG_OTA`, under BitBang > Updates in
menuconfig). With it off, the device says it cannot update itself and
refuses any upload.

Turning it on costs flash, not RAM:

- A second app slot. On an 8 MB part that is 3 MB.
- A cap on image size. Each image has to fit in one slot, which is less than
  a single-slot table would give it.
- The code is a few KB. Its RAM is under 100 bytes.

It also needs two things from your build, covered below: a partition table
with two app slots, and rollback in the bootloader.

## The partition table

The repo root has two ready-made tables:

- `partitions/ota_8mb.csv`: two 3 MB slots on 8 MB flash.
- `partitions/ota_4mb.csv`: two slots of 0x1F0000 (about 1.94 MB) on 4 MB
  flash.

The 8 MB table:

    # Name,     Type, SubType, Offset,   Size,     Flags
    nvs,        data, nvs,     0x9000,   0x15000,
    otadata,    data, ota,     0x1e000,  0x2000,
    ota_0,      app,  ota_0,   0x20000,  0x300000,
    ota_1,      app,  ota_1,   0x320000, 0x300000,

The 4 MB table is the same up to `ota_0`, which starts at the same offset.
Its two slots are 0x1F0000 each, at 0x20000 and 0x210000.

Why each part is where it is:

- **nvs stays at 0x9000, 84 KB.** That is where it sits in every BitBang
  example's single-slot table. The device's identity lives in nvs, and the
  UID is what its URL addresses. Moving nvs would give every device a new
  identity on the very update that introduced updates.
- **otadata** records which slot to boot and whether that slot is still on
  probation. Without it the bootloader has nothing to roll back to.
- **No phy_init.** Nothing reads it unless
  `CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION` is set. By default the radio's init
  data is compiled into the app.
- **Slot size.** The 8 MB slots are generous on purpose. Example images are
  1.4 to 1.7 MB today. A slot too small for the next image is a device that
  can no longer be updated remotely, which is the one failure the table
  exists to prevent. About 1.9 MB is left unallocated for an app that wants a
  filesystem.
- **4 MB headroom is tight.** The two slots split what is left evenly, with
  nothing spare. Against the largest example image (1.7 MB) that leaves
  about 240 KB. Check your app's image against it before shipping.

Point your project at a table with a path relative to the project directory:

    CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="path/to/partitions/ota_8mb.csv"

A device moves from a single-slot table to a two-slot one with one flash
over USB. After that, updates can go over BitBang.

## Rollback in the bootloader

An update has to be able to undo itself. With rollback enabled, an image
written by an update boots "on probation" (the IDF state
`ESP_OTA_IMG_PENDING_VERIFY`). If the app does not mark it valid, the
bootloader goes back to the previous slot on the next reset.

Two config lines turn this on:

    CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
    CONFIG_APP_ROLLBACK_ENABLE=y

The library enforces the first one at build time. `bitbang_ota.c` has:

    #if CONFIG_BITBANG_OTA && !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    #error "CONFIG_BITBANG_OTA needs CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y, or a bad update is never rolled back."
    #endif

The check exists because nothing looks wrong without rollback. The
bootloader never puts an image on probation, so the code that would accept
or undo it returns early. The code is all present and reads correctly, but
a bad image is never undone. The camera example ran that way until a diff of
its generated config turned it up.

## Enable updates in your app

1. **Turn updates on.** In your `sdkconfig.defaults`:

        CONFIG_BITBANG_OTA=y

2. **Use a two-slot table.** Pick the table for your flash size. Set the
   flash size too, since the board is yours to set:

        CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y
        CONFIG_PARTITION_TABLE_CUSTOM=y
        CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="path/to/bitbang-esp32/partitions/ota_8mb.csv"
        CONFIG_PARTITION_TABLE_FILENAME="path/to/bitbang-esp32/partitions/ota_8mb.csv"
        CONFIG_PARTITION_TABLE_OFFSET=0x8000

   The paths are relative to your project directory.

3. **Turn on rollback.** Without the first line the build stops with the
   `#error` above:

        CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
        CONFIG_APP_ROLLBACK_ENABLE=y

4. **Add the components.** Your `main` needs `bitbang_ota` to call
   `bitbang_ota_active()`, and `app_update` for `esp_ota_ops.h`. In
   `main/CMakeLists.txt`, add them to `REQUIRES` (the camera lists
   `bitbang_ota` and `app_update` there).

5. **Write probation and acceptance.** See the next section. Today this is
   your app's job. The library does not do it.

6. **Stand down while an upload runs.** If your app streams, pause it while
   `bitbang_ota_active()` is true. See "What the device does during an
   upload".

7. **Check the image size.** Build, then compare the size of
   `build/<project>.bin` with the slot size. Leave room for the images that
   come after this one.

8. **Flash once over USB.** This writes the new partition table and the
   first image. From then on, updates can go through the `/*ota` page.

## Probation and acceptance: your app's job

With rollback on, the bootloader undoes an unaccepted image only on a reset.
Two things are left to the app:

- **When to accept.** Marking the image valid is a policy decision, and it is
  the whole safety of remote updates. If an app marks valid at the end of
  `app_main`, every image that starts is accepted, including one that can
  never reach the network again. That image is a device someone has to
  recover over USB.
- **Forcing the reset.** An image that boots, keeps running, and cannot be
  reached never resets on its own. So nothing would roll it back.

Today an app that turns on updates must do both itself. The camera example
does it in `examples/bitbang_camera/main/bitbang_camera_main.c`. The project
plan notes that this logic may move into the library if a second app turns
on updates. Until then, copy the camera's approach.

### What the camera does

- **Accept on registration.** It marks the image valid the first time
  signaling registers, that is, the first time `on_state` reports
  `BITBANG_PROTO_CONNECTED`. Registering exercises everything an update could
  break: Wi-Fi, sockets, TLS, the identity in nvs, and the server agreeing
  the device is who it says. An image that gets that far is one a person can
  still reach and re-flash. Later registrations are ordinary reconnects and
  are ignored.
- **A deadline.** Early in `app_main`, before anything that could hang, it
  arms a one-shot timer, but only if the running image is on probation. If
  the image has not registered in 10 minutes (`PROBATION_LIMIT_US`), the
  timer restarts the device and the bootloader goes back to the previous
  image.
- **Erring long.** Registering normally takes seconds. The device cannot
  tell "this update broke the network" from "the network is down right
  now", and 10 minutes is past any outage worth waiting out. Reverting a good
  image costs one more upload. Failing to revert a bad one costs a trip with
  a USB cable.
- **No loop.** The image the bootloader falls back to is already valid, not
  on probation. If the network really is down, that image keeps running and
  nothing reverts again.
- **USB flashes are left alone.** An image flashed over USB is never on
  probation, so the timer is not armed and there is nothing to accept.

### The code

This is the camera's logic, trimmed of logging. It uses only IDF calls and
the library's `on_state` hook (see [api.md](api.md) for `bitbang_config_t`).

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
        (void) arg;
        /* Never registered. The restart is what lets the bootloader roll back. */
        esp_restart();
    }

    /* Call early in app_main. Arms nothing unless this image came by update
     * and has not been accepted. */
    static void watch_probation(void)
    {
        if (!on_probation()) {
            return;
        }
        const esp_timer_create_args_t args = {
            .callback = probation_expired,
            .name = "probation",
        };
        if (esp_timer_create(&args, &s_probation_timer) != ESP_OK) {
            return;     /* can still be accepted, but will not roll itself back */
        }
        esp_timer_start_once(s_probation_timer, PROBATION_LIMIT_US);
    }

    /* Call on the first registration, and nowhere earlier. */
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

    static void on_state(bitbang_protocol_state_t state, void *user)
    {
        (void) user;
        if (state == BITBANG_PROTO_CONNECTED) {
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

The camera stops the timer before its early returns in
`mark_running_image_valid`. That way no path leaves the deadline armed once
registration has happened.

## Who can upload

The endpoint is a reserved path, `/__bitbang/ota`. Everything under
`/__bitbang/` belongs to BitBang. Your app's own HTTP server never sees these
requests, and an app cannot register a handler that shadows the path. That
matters here: a shadowed update path would remove the only way to fix that
app remotely.

The endpoint itself does no check of its own beyond the connection. A
browser reaches the device only with its URL,
`https://<server>/<uid>#<access code>`, and the device rejects a connection
without the right access code. So anyone holding that URL can open the
update page and upload. Treat the URL, and anything that shows it (the boot
log, a QR code, the settings page), as access to the device's firmware.

## The update page

The browser side is served by the BitBang server, not by the device. It is
a "meta-page": open the device's URL with `/*ota` after the access code,
for example `https://<server>/<uid>#<access code>/*ota`. The page's HTML
comes from the server. Only the data comes from the device. So a fix to the
page reaches every device without updating any of them.

What the user sees:

1. **What is running.** The page asks the device (`GET /__bitbang/ota`) and
   shows the version, project, build date and time, ESP-IDF version, the
   slot it is running from, and the start of the ELF SHA-256. Next to the
   slot is the probation state:
   - "confirmed": the image is valid.
   - "on probation": it boots on probation and is confirmed once the device
     registers.
   - "not from an update": a USB flash, never on probation.
   - Anything else ("invalid", "aborted") is shown in red.
2. **No second slot.** If the device reports no target slot, the upload area
   is hidden. The page says the build has a single app slot and needs a
   two-slot table flashed over USB once. If the device answers 404, the page
   says its firmware has no update endpoint and needs one USB flash.
3. **Choosing a file.** The user drops a `.bin` on the page or clicks to
   pick one. Before uploading, the page reads the file's header. It refuses
   a file that is not an ESP image or has no app descriptor. Otherwise it
   shows the file's name, size against the slot size, version, project and
   build time.
4. **Warnings before install.**
   - Larger than the slot: the Install button is disabled.
   - A different project from the one running: the button reads "Install
     anyway", with a warning to check the image is meant for this device.
   - The same version as the one running: a note that reinstalling is
     harmless, just slow.
5. **Uploading.** A progress bar shows bytes sent, rate, and time left.
   When all bytes are out, it says it is waiting for the device to finish
   writing.
6. **The result.** On success it says how many bytes went to which slot and
   that the device is restarting. On a refusal it shows the device's error
   and offers the upload again.
7. **Waiting for the device.** The page polls every 3 seconds for up to 3
   minutes:
   - Back on the new image and valid: "Updated. Running <version> from
     <slot>."
   - Back on the same slot and version as before: the update was rolled
     back.
   - Reachable but still on probation on two polls in a row: the image has
     registered but does not accept itself, so the bootloader will put the
     previous image back at the next reset. This is what an app missing the
     acceptance code above looks like.
   - Reachable but with no update endpoint: the new image cannot take the
     next update. The page says a power cycle now restores the previous
     image if the new one has not accepted itself, and that otherwise the
     next update has to go over USB.
   - Not back after 3 minutes: the page asks the user to reload once the
     device is online.

## The endpoint

`/__bitbang/ota` takes two methods.

**GET** returns JSON describing what is running:

    {"running":"ota_1","state":"pending-verify","target":"ota_0",
     "target_size":3145728,"version":"...","project":"bitbang_camera",
     "date":"...","time":"...","idf":"v5.5.5","sha256":"..."}

- `state` is one of `new`, `pending-verify`, `valid`, `invalid`, `aborted`,
  `undefined`.
- `target` and `target_size` are absent when the table has one app slot or
  `CONFIG_BITBANG_OTA` is off. A page reads that as "this build cannot update
  itself".
- The rest comes from the app descriptor. `sha256` is the ELF hash, which is
  regenerated on every link.

This exists separately from the upload because "on probation" is otherwise
invisible. Without it, the only way to learn whether an image had been
accepted was to reset the device and see which slot came back.

**POST** takes the raw image as the request body. Other methods get 405. A
POST with no body gets 400.

## What the device does during an upload

1. **Opens the inactive slot** (`bitbang_ota_begin`). If updates are off or
   the table has one app slot, it answers 501 with a plain message. Nothing
   is erased yet.
2. **Raises `bitbang_ota_active()`**, before the first byte is read. Anything
   standing down has done so by the time flash is programmed.
3. **Checks the first byte** (`bitbang_ota_feed`). It must be the ESP image
   magic. Only then is the slot erased. A mistaken upload, a JPEG say, is
   refused with "not a firmware image" and the previous image stays intact
   in the other slot.
4. **Streams into flash** a chunk at a time. The image is never assembled in
   memory. If no chunk arrives for 30 seconds, the upload fails with "timed
   out after N bytes".
5. **Verifies and selects** (`bitbang_ota_commit`). IDF validates the image
   just written, checksum included, so a truncated upload is refused here
   and not at the next boot. Then the new slot is selected for the next
   boot.
6. **Replies, then restarts.** On success the reply is 200 with
   `{"ok":true,"bytes":N,"partition":"ota_0","next":"rebooting"}`. The
   device waits 1.5 seconds so the reply reaches the browser, then restarts.
   `bitbang_ota_active()` stays true until then, so nothing resumes in that
   window.

The library adds no check of its own on what the image is. It does not
compare project names. That warning is the page's, and the user can install
anyway.

## Standing down while an upload runs

An update comes from outside, so your app knows one is happening only if it
asks. A firmware write is disruptive twice over:

- Programming flash stops every task running from flash for the duration.
- The image shares one SCTP association with whatever else the device is
  sending, and the two starve each other. On the camera, an upload competing
  with video ran at 33 KB/s on a link that had carried 258 KB/s of video a
  moment before, and the video started failing sends.

So an app that streams should poll `bitbang_ota_active()` and pause while it
is true. It is a poll and not a callback: the caller is a loop already, and
a flag cannot be missed the way a notification can.

    #include "bitbang_ota.h"

    for (;;) {
        if (bitbang_ota_active()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        /* capture and send */
    }

The camera does this in two places:

- `camera_server.c` checks before taking a frame buffer, so no buffer is
  taken. It logs once when it pauses and once when it resumes. While paused
  it pins the camera driver's log tag (`cam_hal`) to none, because the
  driver keeps capturing and reports truncated frames once per frame.
- `audio_stream.c` drops finished audio frames while an update is active.
  They are not held, since they are stale by the time the write finishes.

The cost is a frozen picture for under a minute on a device that is about to
restart anyway. Even with video paused, expect the upload to be slower while
a viewer is connected.

## Failure handling

Every failure before the restart ends the session cleanly. The partially
written slot is abandoned, `bitbang_ota_active()` goes back to false, and
the device keeps running the image it had. Your streams resume.

| What went wrong | Reply | Error text |
| --- | --- | --- |
| Updates off in this build | 501 | `updates are off in this build (CONFIG_BITBANG_OTA)` |
| One app slot in the table | 501 | `no OTA partition; this build cannot update itself` |
| First byte is not the image magic | 400 | `not a firmware image` |
| Slot could not be opened | 400 | `could not open <slot>` |
| Flash write failed | 400 | `write failed at N bytes` |
| No data for 30 seconds | 400 | `timed out after N bytes` |
| Empty body | 400 | `empty image` |
| Image fails validation | 400 | `image is not valid (<IDF error>)` |
| New slot could not be selected | 400 | `could not select <slot>` |

The 400 replies are JSON: `{"ok":false,"bytes":N,"partition":"...",
"error":"..."}`. The device logs the same error.

After the restart, failures are handled by probation and rollback:

- The image boots and registers: your app accepts it. Done.
- The image boots but never registers: your app's deadline restarts the
  device, and the bootloader goes back to the previous image.
- The image resets before it is accepted, for example by crashing: the
  bootloader goes back to the previous image on that reset.
- The image registers but your app never accepts it: it keeps running until
  the next reset, then the bootloader goes back. The update page reports
  this case.

## Worked example: the camera

`examples/bitbang_camera` has updates on. Its `sdkconfig.defaults`:

    CONFIG_BITBANG_OTA=y
    CONFIG_PARTITION_TABLE_CUSTOM=y
    CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="../../partitions/ota_8mb.csv"
    CONFIG_PARTITION_TABLE_FILENAME="../../partitions/ota_8mb.csv"
    CONFIG_PARTITION_TABLE_OFFSET=0x8000

    CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
    CONFIG_APP_ROLLBACK_ENABLE=y

It has no filesystem partition. Its page is embedded in the app image.

To update it:

1. Build the new firmware.
2. Open `/*ota` on the device, after the access code in the URL.
3. Upload `build/bitbang_camera.bin`.
4. The device restarts into it. The new image is on probation until it
   registers with the server. If it has not within 10 minutes, the device
   restarts and the bootloader goes back to the previous image.

Expect the upload to be slow while video is playing, since the two share
one connection.

## API reference

From `bitbang_ota.h`. Most apps need only `bitbang_ota_active()`. The rest
is what the library's HTTP side calls, listed so you know what it does.

- `BITBANG_OTA_PATH`: `"/__bitbang/ota"`.
- `bool bitbang_ota_active(void)`: true from just before the first byte is
  read until the update fails. On success it stays true until the restart.
  Safe to poll from any task.
- `char *bitbang_ota_status_json(void)`: the GET reply. The caller frees it.
  NULL if out of memory.
- `esp_err_t bitbang_ota_begin(char *err, size_t errlen)`: opens the
  inactive slot without erasing it. `ESP_ERR_NOT_SUPPORTED` with one app
  slot or updates off.
- `esp_err_t bitbang_ota_feed(const void *data, size_t len, char *err,
  size_t errlen)`: the next piece, in order. The first call checks the image
  magic before erasing.
- `esp_err_t bitbang_ota_commit(char *err, size_t errlen)`: validates and
  selects for next boot. Ends the session either way. Does not restart; the
  caller does.
- `void bitbang_ota_cancel(void)`: ends the session without selecting
  anything. Safe with no session open.
- `size_t bitbang_ota_written(void)`, `const char *bitbang_ota_partition(void)`:
  bytes fed and the target slot's label. They keep their values after the
  session ends, until the next begin.

There is one session at a time, because there is one inactive slot.
