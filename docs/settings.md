# Settings

Every bitBang device has a settings page. Your firmware declares a table of
settings, each with a getter and a setter, and bitBang renders it in the
browser, checks every write against the declaration, saves the value to NVS
and puts it back at the next boot. You write no HTML and no JSON.

This guide covers `bitbang_settings.h`, the HTTP endpoint behind the page, and
the panel you can embed in your own page. Options are in
[configuration.md](configuration.md). The log level control is drawn on the
console, which is in [console.md](console.md).

## A first table

```c
#include "bitbang_settings.h"

static bool s_relay;

static bool relay_get(void) { return s_relay; }

static esp_err_t relay_set(bool on, char *err, size_t errlen)
{
    s_relay = on;
    gpio_set_level(RELAY_GPIO, on);
    return ESP_OK;
}

static long free_get(void)
{
    return (long) heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
}

static const bitbang_setting_t SETTINGS[] = {
    { .key = "relay", .type = BITBANG_SETTING_BOOL, .group = "Hello",
      .name = "Relay", .get_bool = relay_get, .set_bool = relay_set },
    /* No setter, so readonly. `live` because it changes on its own. */
    { .key = "free_heap", .type = BITBANG_SETTING_INT, .group = "Hello",
      .name = "Free memory", .unit = "bytes", .live = true,
      .get_int = free_get },
};

void app_main(void)
{
    /* ... nvs_flash_init, GPIO setup ... */
    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(bitbang_init(&cfg));
    httpd_handle_t page = page_start();
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));
    ESP_ERROR_CHECK(bitbang_start(page));
}
```

The settings page gets a Hello tab with a Relay checkbox and a free memory
readout, and the relay's state survives a reboot. `examples/hello` registers
the same table without the relay.

## Declaring settings

A setting is one `bitbang_setting_t`. The registry keeps a pointer to your
table rather than a copy, so the table must outlive the call (it is normally
`static const`). Fields you leave out are zero or NULL, which is the right
default for almost all of them.

| Field | Type | Meaning |
|---|---|---|
| `key` | `const char *` | Names the setting in requests and in NVS. Never shown. See [Keys](#keys). |
| `type` | `bitbang_setting_type_t` | One of the [setting types](#setting-types). |
| `group` | `const char *` | The tab label, used verbatim. A row with no group goes on a tab called "Other". |
| `panel` | `const char *` | The panel that draws it. NULL means the settings panel. The log level uses `"console"`. The setting is still written, saved, reset and exported like any other. |
| `section` | `const char *` | A heading within the tab, shown wherever it changes from the row before. |
| `name` | `const char *` | The label. NULL derives one from the key: `_` becomes a space and the first letter is capitalized. |
| `unit` | `const char *` | Shown beside the value, such as `"ms"`. |
| `render` | `const char *` | `"slider"` for an INT with a range, `"radio"` for an ENUM, `"copy"` for a readonly STR (adds a copy button). NULL for the type's default control. |
| `hint` | `const char *` | One sentence saying what the setting does, shown as a tooltip on a dotted-underlined label. Use it only where the label doesn't explain itself. |
| `confirm` | `const char *` | ACTION only. A question asked, with Yes and No, before the action runs. |
| `done` | `const char *` | ACTION only. What the page says once it ran, in place of "applied", and keeps showing. |
| `min`, `max`, `step` | `long` | INT only. The range is enforced when `min != max`; all zero means unbounded. `step` goes to the page but isn't enforced. |
| `choices` | `const char *const *` | ENUM only. A NULL-terminated list of strings. |
| `maxlen` | `int` | STR only. The longest accepted value, in bytes. 0 means no limit. |
| `defval` | `const char *` | The default, as text the way a caller would send it: `"12"`, `"true"`, `"VGA"`. NULL means the value read at registration. See [Defaults](#defaults). |
| `guest` | `bool` | The share link may change it. See [Access](#access). |
| `access`, `see` | `uint64_t` | Permission bits to change and to see the row. See [Access](#access). |
| `secret` | `bool` | STR only. Shown in a password field and never exported. |
| `reboot` | `bool` | Takes effect after a restart. The page says "requires restart"; nothing restarts for you. The Device tab's Restart is there for it. |
| `readonly` | `bool` | Not editable. A setting with no setter is readonly whatever this says. |
| `ro_reason` | `const char *` | Why it is readonly. Shown beside the value, and returned as the error for a write. |
| `no_save` | `bool` | Not kept across a reboot. See [Persistence](#persistence). |
| `live` | `bool` | The value changes with nobody writing it (uptime, free memory, an address), so the page keeps re-reading it. |
| `config` | `bool` | The value describes the hardware, such as a pin. Restoring a tab's or the whole device's defaults leaves it alone; resetting the key alone still resets it. |
| `refine` | function | Adjusts how the setting looks right now. See [Settings that change with conditions](#settings-that-change-with-conditions). |
| `get_bool`, `set_bool` | functions | BOOL getter and setter. |
| `get_int`, `set_int` | functions | INT getter and setter. |
| `get_str`, `set_str` | functions | ENUM and STR getter and setter. |
| `run` | function | ACTION. |
| `get_pending_str` | function | STR only. A value written but not in force yet, or NULL. See [Staged values](#staged-values). |

Only the getter and setter pair that matches `type` is used.

### Keys

- An application's keys contain no dot. Dotted keys, `<protocol>.<key>`, are
  for bitBang's components, such as `console.log_level` and `wifi.ssid`.
- An application key is at most 15 characters. A longer key still works on the
  page but isn't saved, and an error is logged. The limits for dotted keys are
  in [Where values are kept](#where-values-are-kept).
- A key is what is saved, so renaming one loses its saved value.
- Two settings with the same key are an error. The registry logs it, and the
  one registered first wins.

## Setting types

| Type | Value on the wire | Getter / setter | Default control | Notes |
|---|---|---|---|---|
| `BITBANG_SETTING_BOOL` | `true` / `false` | `get_bool` / `set_bool` | Checkbox | |
| `BITBANG_SETTING_INT` | number | `get_int` / `set_int` | Number field, or a slider with `render = "slider"` and a range | A non-integer is truncated to a `long`. |
| `BITBANG_SETTING_ENUM` | string, one of `choices` | `get_str` / `set_str` | Drop-down list, or radio buttons with `render = "radio"` | Values are always the strings, never an index. |
| `BITBANG_SETTING_STR` | string | `get_str` / `set_str` | Text field, or a password field with `secret` | |
| `BITBANG_SETTING_ACTION` | none | `run` | Button | No value, no default, never saved or exported. |

A readonly setting of any type renders as plain text; a readonly bool reads
"on" or "off".

## Getters, setters and errors

A getter runs every time the page asks for the declaration, which can be every
few seconds, so keep it cheap and don't log from it.

By the time a setter runs, the value has the right type and, for an INT, is
inside `min..max` (when `min != max`); for an ENUM, is one of the current
choices; for a STR, is no longer than `maxlen`. Anything else is the setter's
job. To refuse, write a reason into `err` and return an error code. The page
shows the reason as it is, so make it say what to do instead. From
`examples/settings_tour`:

```c
static esp_err_t label_set(const char *v, char *err, size_t errlen)
{
    if (strchr(v, ' ') != NULL) {
        snprintf(err, errlen, "no spaces -- try a dash");
        return ESP_FAIL;
    }
    strlcpy(s_label, v, sizeof(s_label));
    return ESP_OK;
}
```

The library passes a buffer of `BITBANG_SETTINGS_ERR_MAX` (96) bytes.

Return `ESP_ERR_INVALID_STATE` when the value is fine but the moment is wrong;
the HTTP side answers 409 rather than 400.

A setter may round or clamp. The reply to a write carries the value read back
from the getter, and the page shows that. In the tour, `interval` has
`step = 100` and its setter rounds down, so 1150 comes back as 1100.

### Mapping values

The getter and setter are where the device's own representation is
translated. In `examples/camera/main/camera_settings.c`, the sensor's JPEG
quality is 4..63 with lower meaning better; the table declares 1..60 with
higher meaning better:

```c
#define QUALITY_FLIP 64

static long quality_get(void)
{
    sensor_t *s = esp_camera_sensor_get();
    return s ? QUALITY_FLIP - (long) s->status.quality : 0;
}

static esp_err_t quality_set(long v, char *err, size_t errlen)
{
    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        snprintf(err, errlen, "no camera");
        return ESP_FAIL;
    }
    if (s->set_quality(s, (int) (QUALITY_FLIP - v)) < 0) {
        snprintf(err, errlen, "the sensor refused it");
        return ESP_FAIL;
    }
    return ESP_OK;
}
```

The frame size is an ENUM whose names map to the driver's `framesize_t` in a
table of their own (`FRAMESIZES`), so the driver's numbers never reach the
page. For a size not in the list the getter returns `"unknown"` rather than a
real name, so it never matches the default and the default is always applied
at boot.

## Settings that change with conditions

A manual gain means nothing while automatic gain is on, and a range may
narrow in another mode. The `refine` hook expresses this. When the
declaration is built, the library fills a `bitbang_setting_view_t` from the
table entry, passes it to `refine`, and sends what comes back:

| View field | Meaning |
|---|---|
| `min`, `max`, `step` | The INT range now. |
| `choices` | The ENUM choices now. |
| `name`, `unit`, `render` | Label, unit and rendering hint now. |
| `enabled` | Starts true. Set false to grey the control out. |
| `why` | The reason shown beside a disabled control. |
| `busy` | Something this started is still running and will end on its own. Implies disabled; the page shows it as waiting and checks back every second. |
| `visible` | Starts true. Set false to remove the row. Prefer `enabled`. |

`group`, `section`, `hint` and the type can't be moved. From the camera
example:

```c
static void agc_gain_refine(bitbang_setting_view_t *v)
{
    if (agc_get()) {
        v->enabled = false;
        v->why = "automatic gain is on";
    }
}
```

Rules for a hook:

- It runs under the settings lock while the declaration is built, and again
  before each write. Keep it cheap and don't write settings from it. Reading
  other settings' state is what it is for.
- Writes are checked against the refined range and choices. In the tour,
  `quality_refine` lowers the maximum to 20 in eco mode, and a write of 40 is
  then refused.
- `enabled = false` is advice to the page, not a lock. A write to a disabled
  setting is accepted and stored, so a manual gain can be set while automatic
  gain is on, and a reset can restore every row. A setting that must refuse
  returns `ESP_ERR_INVALID_STATE` from its setter.
- A hook describes the range; it doesn't change values. If a narrowed range
  leaves the current value outside it, the setter that narrowed it should
  bring the value back in, as the tour's `mode_set` does with
  `bitbang_settings_set("quality", ...)`.

### Telling the page that other rows changed

When a setter changes how other settings look, call
`bitbang_settings_invalidate` from inside it, and the reply to that write
tells the page to re-read:

```c
static esp_err_t agc_set_and_tell(bool v, char *err, size_t errlen)
{
    esp_err_t rc = agc_set(v, err, errlen);
    if (rc == ESP_OK) bitbang_settings_invalidate(NULL);
    return rc;
}
```

Pass a group name to re-read that tab only, or NULL for everything (one
fetch, and always right). Call it after any `bitbang_settings_set` in the same
setter, since each of those clears the request. It only makes the refresh
immediate; the page also re-reads everything when its window regains focus.

### Changes that finish later

`bitbang_settings_touch()` moves the version the page polls without a write.
Use it when a change completes after the request that started it was
answered. Wi-Fi's Apply answers at once and calls this when the new network is
committed or rolled back.

### Staged values

For a STR whose writes take effect only when an ACTION commits them, provide
`get_pending_str`. While it returns something different from the getter, the
page shows the pending value in the field and marks it pending (just
"pending" for a secret). The Wi-Fi network and password work this way.

## Access

Each browser session has a permission mask from the link it came in on (see
[The device's links](api.md#the-devices-links)). The owner link has every
bit. The share link can read the settings page and change only rows marked
`guest`. The bits are in `bitbang_access.h`.

| Field | Default | Effect |
|---|---|---|
| `guest` | false | Changing it needs `BB_ACCESS_SETTINGS`, which the share link has. Unmarked rows need `BB_ACCESS_SETTINGS_ADMIN` (owner only). Ignored on a `config` row. |
| `access` | 0 | A bit of its own to change it, or run it for an ACTION: `BB_ACCESS_RESTART`, `BB_ACCESS_WIFI`, or one of the app's (bits 32-63). Overrides `guest`. |
| `see` | 0 | A bit needed to see the row at all. 0 means `BB_ACCESS_SETTINGS_READ`, which every link has. |

- A session that may not change a writable row doesn't get the row. Readonly
  rows are shown to every session that may see them.
- A write to a row the session can't see answers 404, as for an unknown key.
  One it can see but not change answers 403.
- Restore defaults needs `BB_ACCESS_SETTINGS_ADMIN` and resets only the rows
  the session may change. Export and import need `BB_ACCESS_BACKUP`.
- A `secret` value is sent, masked only by the panel, to every session that
  can see the row. Give it a `see` bit to keep it from the share link, as the
  Wi-Fi password does with `BB_ACCESS_WIFI`.
- Calls from firmware (`bitbang_settings_set` and the rest) aren't checked.

The camera example marks its Image, Exposure, Gain and White balance rows
`guest`, so a viewer can make the picture look right but can't change the
frame size every viewer's connection carries.

## Registering a table

```c
esp_err_t bitbang_settings_register(const bitbang_setting_t *settings,
                                    size_t count,
                                    bitbang_settings_init_t init);

esp_err_t bitbang_settings_register_component(const bitbang_setting_t *settings,
                                              size_t count,
                                              bitbang_settings_init_t init);
```

Applications use `bitbang_settings_register`. `_register_component` is for
tables whose keys are `<protocol>.<key>`. Registering a dotted key with the
first, or an undotted one with the second, logs an error but registers the
setting anyway.

Both return `ESP_ERR_INVALID_ARG` for a NULL table or a count of 0, and
`ESP_ERR_NO_MEM` when eight tables are already registered (bitBang's own use
up to four) or the lock can't be created. Problems with individual settings
are logged, never returned.

### What registration does

1. Every saveable setting with no `defval` is read once, and that reading
   becomes its default.
2. Then, one decision per saveable row:
   - A saved value is applied, under either init mode.
   - With nothing saved and `BITBANG_SETTINGS_INIT_DEFAULTS`, the declared
     `defval` is applied. A default read in step 1 is never applied, since it
     is already the value.
   - If the getter already reports the wanted value, the setter isn't called.
   - Otherwise the value goes through the same checks and setter as a write
     from the page. A refused value is logged and the setting left as it is.

The log names each value it applies:

```
I (812) bb_persist: framesize: default VGA (was unknown)
I (815) bb_persist: quality: restored 40 (was 52)
W (816) bb_persist: interval: saved value "50" refused: out of range, 100 to 10000
I (818) bb_persist: 20 defaults read, 1 restored, 1 set to a default (some refused, above)
```

Because reading comes first, Restore defaults always goes back to the state
the device started in, however often it has been configured since.

### Init modes

| Mode | With nothing saved | Use it when |
|---|---|---|
| `BITBANG_SETTINGS_INIT_AS_FOUND` | No setter runs. The table takes what the getters report. | Something else has already put the hardware in a known state, and the table is a window onto it. |
| `BITBANG_SETTINGS_INIT_DEFAULTS` | Every setting with a `defval` is set to it, unless it is already there. | The table is the authority on how the device comes up. Usually the right choice for a table that declares defaults. |

With `INIT_DEFAULTS`, a setter that does real work, such as reprogramming a
camera sensor, does it at boot, and a default the hardware can't reach fails
there and is logged.

### Defaults

A setting's default is its `defval`, or failing that the value it read as at
registration. The page and reset treat the two the same, so write `defval`
only when you want a default other than what the device comes up with. The
camera table declares defaults for `framesize` and `quality` only; its other
20 rows take theirs from the sensor.

A readonly setting and an ACTION have no default. Neither does a setting that
isn't saveable and declares no `defval`.

A `defval` is parsed as the setting's type: for BOOL, `"true"` or `"1"` is
true and anything else false; for INT, it is read with `strtol`. A default
that doesn't fit its own declaration is refused at the first boot with
`INIT_DEFAULTS`, or when someone resets it.

### When to register

Register when the thing being configured is ready to be read and written. For
a camera that is after `esp_camera_init`; before it, the getters answer for an
unprogrammed sensor, and those answers would become the defaults. If a setter
drives a pin, configure the pin first, since registration may call the setter.

Register before `bitbang_start`, so the table is there before a browser can
ask for it.

### Tab order

Tabs appear in the order of their first row, tables in registration order,
and rows in table order. Nothing is sorted. bitBang's own tables (the Device
tab) are registered inside `bitbang_start`, so a table registered before it
comes first.

With `cfg.settings = false`, bitBang registers none of its own tables and
doesn't serve the settings page or panel. Your tables still work from code
and over the HTTP endpoint.

## Persistence

Every writable setting with a getter is saved unless it says `no_save`. These
are never saved, whatever the table says:

- a readonly setting, or one with no setter
- an ACTION
- a `live` setting

Use `no_save` for a value its owner keeps somewhere of its own, a secret the
owner wants stored elsewhere, or something meant for this session only. The
Wi-Fi network and password are `no_save` because the Wi-Fi code stores them
itself once a network has worked.

### Where values are kept

Values are stored in NVS as strings, in the same text form as `defval`.

| Key | NVS namespace | NVS key |
|---|---|---|
| `quality` (application) | `bb_settings` | `quality` |
| `console.log_level` (component) | `bb_console` | `log_level` |
| `wifi.ssid` (component) | `bb_wifi` | `ssid` |

Limits, from NVS:

- An application key is at most 15 characters.
- A dotted key has one dot, a protocol of at most 12 characters, and at most
  15 after the dot. The protocol may not be `settings`.
- A saved value is at most 31 characters. A longer one is logged ("value too
  long to keep") and not saved, never truncated.

A key that breaks these rules works on the page but is never saved, and an
error is logged at registration.

`bitbang_init` never erases NVS. The examples erase and re-initialize it
themselves when `nvs_flash_init` reports `ESP_ERR_NVS_NO_FREE_PAGES` or
`ESP_ERR_NVS_NEW_VERSION_FOUND`.

### When values are written

A successful write marks the setting, and a timer writes all marked settings
to flash 1.5 seconds after the last write. A dragged slider costs one flash
write, not one per step. If the timer can't be armed, the value is written at
once.

Call `bitbang_settings_flush()` before anything that would lose that last 1.5
seconds, such as `esp_restart()`, a partition switch, or a power-down the
device can see coming. A failed flash write is logged and otherwise ignored.

## Using settings from code

The registry works whether or not the settings page is served, and writes
from code go through the same checks as writes from the page.

### bitbang_settings_set

```c
esp_err_t bitbang_settings_set(const char *key, const cJSON *value,
                               char *err, size_t errlen);
```

Sets one setting of any type, with a cJSON item of the setting's type. For an
ACTION, pass NULL and the action runs. A successful write is saved like one
from the page.

| Returns | When |
|---|---|
| `ESP_OK` | The setter accepted the value. |
| `ESP_ERR_NOT_FOUND` | No such key. |
| `ESP_ERR_NOT_SUPPORTED` | The setting is readonly. |
| `ESP_ERR_INVALID_ARG` | The value doesn't fit the declaration (wrong type, out of range, not a choice, too long), or `key` is NULL. |
| anything else | Whatever the setter returned. |

`err` receives the reason, such as "expected a number", "out of range, 1 to
63", or the setter's own message. The tour's `set_int` and `set_str` helpers
in `main/settings_table.c` wrap it.

Calling it from a setter is safe, since the lock is recursive. Use it rather
than writing another setting's variable directly, or the change isn't
checked, saved, or seen by the page.

### bitbang_settings_get

```c
cJSON *bitbang_settings_get(const char *key);
```

Returns the current value in its own type, or NULL for an unknown key or an
ACTION. Free it with `cJSON_Delete`. It is for reading a setting you didn't
declare, such as `console.log_level`.

### bitbang_settings_reset

```c
esp_err_t bitbang_settings_reset(const char *key, const char *group);
```

| Call | Resets |
|---|---|
| `(key, NULL)` | That one setting, `config` or not. |
| `(NULL, group)` | Every setting with a default on that tab, except `config` rows. |
| `(NULL, NULL)` | Every setting with a default, except `config` rows. |

Each reset goes through the normal write path, so the setter runs and the
value is saved. For one key it returns `ESP_OK`, `ESP_ERR_NOT_FOUND`,
`ESP_ERR_INVALID_STATE` when the setting has no default, or whatever refused
it. For a group or everything it always returns `ESP_OK`, logging each
refusal.

### bitbang_settings_preset and bitbang_settings_stored

```c
esp_err_t bitbang_settings_preset(const char *key, const cJSON *value,
                                  char *err, size_t errlen);
bool bitbang_settings_stored(const char *key, char *buf, size_t n);
```

`bitbang_settings_preset` sets a setting that may not be registered yet. For a
registered key it is `bitbang_settings_set`. Otherwise it stores the value (a
bool, a whole number or a string) and the setting starts from it when its
table registers, checked then like any saved value. It returns
`ESP_ERR_INVALID_ARG` for a value or key that can't be kept, with `err` saying
why, and `ESP_FAIL` when storing failed. The serial setup commands use it to
set `led.pin` and the like before the app has registered anything.

`bitbang_settings_stored` copies the stored text of a setting into `buf`,
whether or not it is registered, and returns false when nothing is stored.
The camera example reads `camera.board` this way to pick the camera's pins
before its settings can register.

### Export and import

```c
cJSON *bitbang_settings_export(void);
esp_err_t bitbang_settings_import(const cJSON *doc, int *applied, int *skipped);
```

Export returns the current values as a flat object, which the caller frees:

```json
{ "framesize": "VGA", "quality": 52, "hmirror": false, "device.server": "bitba.ng" }
```

It includes readonly values, as a record. It leaves out actions, secrets,
`no_save` settings and `live` settings, so nothing about Wi-Fi is in it.

Import applies such a document in registration order, not the document's
order, so a table controls the sequence when one setting affects what another
accepts. It never fails as a whole:

- an ACTION named in the document is never run;
- a readonly key is expected and not counted;
- an unknown key or a refused value counts as skipped, and a refusal is
  logged;
- a key the document doesn't mention is left as it is.

`applied` and `skipped` may be NULL. It returns `ESP_ERR_INVALID_ARG` only
when `doc` isn't a JSON object. To reach a known state, reset first and then
import.

## Log level and log pins

`console.log_level` is an ENUM with the choices `none`, `error`, `warn`,
`info`, `debug` and `verbose`, defaulting to the build's
`CONFIG_LOG_DEFAULT_LEVEL`. It is in the Device group with
`panel = "console"`, so it is drawn on the console; with `BITBANG_CONSOLE`
off it appears on the Device tab instead. It is saved like any other setting.

Its setter calls `esp_log_level_set("*", level)`. That is the runtime level
only; messages above `CONFIG_LOG_MAXIMUM_LEVEL` were compiled out. Because
`"*"` overwrites every per-tag level, a tag you quietened at boot would come
back the next time someone changes the level. Pin it instead:

```c
esp_err_t bitbang_settings_log_pin(const char *tag, int ceiling);
```

- The tag is held at or below `ceiling`, such as `ESP_LOG_WARN`, now and after
  every later change of the log level. Its level is the lower of the ceiling
  and the global level.
- Pinning a tag again moves its ceiling.
- A negative ceiling lifts the pin and returns the tag to the global level.
  Lifting a tag that isn't pinned returns `ESP_ERR_NOT_FOUND`.
- Up to eight tags can be pinned; a ninth returns `ESP_ERR_NO_MEM`.
- The tag string is kept by reference, so it must live forever (a literal).

bitBang pins `kvs_webrtc` to warn in `bitbang_start` (unless
`CONFIG_BITBANG_KVS_DEBUG_LOG` is set), because it logs two lines per
data-channel message, and `QRCODE` to warn when it draws the QR code. To get
the `kvs_webrtc` lines back:

```c
bitbang_settings_log_pin("kvs_webrtc", -1);
```

## The Device tab

With `cfg.settings` (the default), `bitbang_start` registers bitBang's own
tables, all in the group Device:

| Key | Shows | Notes |
|---|---|---|
| `device.url` | Shareable link, no admin | The share link, with a copy button. Seen only with `BB_ACCESS_CODES` (the owner link). |
| `device.ip` | IP address | Empty until DHCP answers. Live. |
| `wifi.network` | Wi-Fi network | The network connected now, "not connected", or "not on Wi-Fi". Live. |
| `wifi.rssi` | Signal, dBm | Live. Hidden while not associated. |
| `wifi.channel` | Channel | Live. Hidden while not associated. |
| `device.server` | Signaling server | `CONFIG_BITBANG_SERVER`. |
| `device.uptime` | Uptime | "42 s", "12 min", "3 h 12 min", "2 d 5 h". Live. |
| `device.mem_internal` | Internal RAM | "N KB free of M KB". Live. |
| `device.mem_psram` | PSRAM | The same, for PSRAM. Live. |
| `device.restart` | Restart | Action with a confirmation, needing `BB_ACCESS_RESTART`. Flushes settings and restarts half a second after answering. |
| `console.log_level` | Log level | See [Log level and log pins](#log-level-and-log-pins). |
| `device.pin` | PIN | `secret`, seen and changed only with `BB_ACCESS_CODES` (the owner link). Saved; its default is the PIN the device started with. Readonly when the app set `cfg.pin`. See [PIN](api.md#pin). |

All but Restart, the log level and the PIN are readonly.

Unless `cfg.led` is false, an LED section follows. Its rows are writable and
saved:

| Key | Shows | Notes |
|---|---|---|
| `led.pin` | LED pin | INT, -1 (none) to the chip's highest GPIO. `config`. Starts from `BITBANG_LED_GPIO` ([LED](configuration.md#led)). |
| `led.active_low` | Lights when low | `config`. |
| `led.open_drain` | Open drain | `config`. Never drives the pin high. |
| `led.on` | LED | The switch. Disabled while there is no pin. |

When bitBang owns Wi-Fi (`cfg.netif` is NULL), a Wi-Fi section follows, seen
and changed only with `BB_ACCESS_WIFI` (the owner link):

| Key | Shows | Notes |
|---|---|---|
| `wifi.ssid` | Network | Staged STR, `no_save`. |
| `wifi.pass` | Password | Staged STR, `secret`, `no_save`. |
| `wifi.apply` | Apply and reconnect | Action with a confirmation. See [From the Device tab](api.md#from-the-device-tab). |
| `wifi.result` | Last change | Readonly, live. Appears when an Apply has failed. |

## The HTTP interface

The settings endpoint is `/__bitbang/settings` (`BITBANG_SETTINGS_PATH`).
bitBang answers it before your own server sees the request, with any
`cfg.bridge`, as `application/json`. You don't need any of this to use the
panel; it is for tools and debugging.

### Requests

| Request | Answer |
|---|---|
| `GET /__bitbang/settings` | `{"rev":47,"settings":[...]}`, the whole declaration. |
| `GET ?rev=47` | `{"rev":47}` when the version is still 47; otherwise the whole declaration. |
| `GET ?g=Camera` | The declaration for that tab only, with the global `rev`. |
| `GET ?export` | The export document. |
| `POST` with `{"k":"quality","v":40}` | A write. See [Write replies](#write-replies). |
| `POST` with `{"k":"beep"}` | Runs an action. |
| `POST ?reset&g=Camera` | Resets that tab, or everything without `g`. No body. Answers with the re-read declaration for the group. |
| `POST ?import` with an export document | `{"applied":N,"skipped":M}`. |

Any other method gets 405. `g` accepts `+` and `%XX` escapes. A session
without `BB_ACCESS_SETTINGS_READ` gets 403 for everything, and the
declaration holds only the rows the session may see (see [Access](#access)).

### The version

`rev` moves on every successful write by any path (the page,
`bitbang_settings_set`, reset, import, restore at boot) and on
`bitbang_settings_touch`. It starts from zero at each boot. A poller sends the
`rev` it has and usually gets back just `{"rev":N}`, without the device
calling a getter. It says nothing about `live` values; a client that wants
those current fetches their group.

### Declaration entries

Each entry has only the keys that apply to it.

| Key | From | Meaning |
|---|---|---|
| `k` | `key` | The key. |
| `t` | `type` | `bool`, `int`, `enum`, `str` or `action`. |
| `g` | `group` | Tab. |
| `p` | `panel` | Panel that draws it, when not the settings panel. |
| `sec` | `section` | Heading within the tab. |
| `n` | `name` (view) | Label. |
| `u` | `unit` (view) | Unit. |
| `r` | `render` (view) | Rendering hint. |
| `hint` | `hint` | Tooltip text. |
| `en` | view | `false` when disabled or busy. Absent means enabled. |
| `why` | view | Why it is disabled. |
| `busy` | view | `true` while something it started is running. |
| `hide` | view | `true` when the row should not be shown. |
| `d` | default | The default as text. Absent when there is none. |
| `v` | getter | The current value. Absent for an action. |
| `min`, `max` | view | INT range, sent when `min != max`. |
| `step` | view | INT step, when nonzero. |
| `o` | view | ENUM choices. |
| `secret` | `secret` | `true` for a secret STR. |
| `pv` | `get_pending_str` | Pending STR value, when it differs from `v`. |
| `maxlen` | `maxlen` | STR length limit. |
| `confirm` | `confirm` | ACTION confirmation question. |
| `rb` | `reboot` | `true` when a change needs a restart. |
| `live` | `live` | `true` for a value that moves on its own. |
| `cfg` | `config` | `true` for a hardware setting. |
| `ro` | readonly | `ro_reason` as a string, or `true`. |

A secret's value is sent in `v` like any other string; the panel masks it,
and only export leaves it out.

### Write replies

A successful write answers 200:

```json
{"k":"quality","v":40,"rev":48}
```

- `v` is the value read back after the setter ran, which may differ from what
  was sent.
- `pv` appears for a staged STR, as in the declaration.
- For an action, `msg` carries its `done` text, and `busy` (with `why`)
  appears when its `refine` hook reports it still running.
- `reload` appears when the setter called `bitbang_settings_invalidate`: a
  group name, or `true` for everything.

A refused write answers `{"k":"quality","error":"out of range, 1 to 60"}`
with a status:

| Status | Cause |
|---|---|
| 400 | No `k`, no body, a body that isn't JSON, or a value that doesn't fit. Also any other setter error that came with a message. |
| 403 | The setting is readonly, or the session may not change it. |
| 404 | No such key, or one the session may not see. |
| 409 | The setter returned `ESP_ERR_INVALID_STATE`. |
| 500 | A setter error with no message, or out of memory. |

## The settings panel

The panel renders whatever the device declares and knows no keys of its own.
The device serves it, and the standalone page, from files built into the
firmware under `/__bitbang__/`, when `cfg.settings` is on.

### The standalone page

Every device has one at `https://<server>/<uid>#<code>/*settings`. From a page
the device serves, a relative link reaches it:

```html
<a href="/*settings">Settings</a>
```

### Embedding the panel

Add an element and the bitBang loader:

```html
<div id=side data-bitbang-page=settings data-bitbang-collapsible></div>
...
<script src=/__bitbang__/bitbang.js></script>
```

`bitbang.js` loads the panel and mounts it in a shadow root inside the
element. Load it this way rather than by the panel's file name. Or as a
drawer, closed until a button opens it:

```html
<button data-bitbang-open=settings></button>
<div data-bitbang-page=settings data-bitbang-drawer></div>
```

| Attribute | Effect |
|---|---|
| `data-bitbang-page=settings` | Mount the settings panel here. |
| `data-bitbang-collapsible` | Add a Hide button that folds the panel to a narrow strip, for a column beside something worth seeing. The folded state is remembered per page. |
| `data-bitbang-drawer` | Instead of a column, a drawer over the page's left edge, closed until opened. It has a pin, which docks it beside the page (remembered per page), and Close; Esc closes it too. On a phone it is a full-width sheet. |
| `data-bitbang-open=settings` | On any button of your page, opens and closes the drawer. An empty button gets bitBang's gear; one with its own content keeps it. A page with a drawer and no such button gets a gear in the top left corner. |
| `data-bitbang-omit=actions` | Leave out the Export, Import and Restore defaults buttons. |

Embedded, the panel has no "Settings" heading, padding or width cap; your
layout decides the column. While folded, the element has the attribute
`data-bb-collapsed`, so your CSS can give the width back:

```css
#side { width: 320px; }
#side[data-bb-collapsed] { width: auto; }
```

The panel's styles are isolated in the shadow root, with two ways in. A
`font-size` on the element overrides the panel's 15px, and everything scales
with it. And the custom properties `--accent`, `--dim`, `--line`, `--bad`,
`--ok` and `--font` can be set on the element or above it.

### What the panel does

- One tab per group, in the device's order. A single group shows no tab bar.
- Section headings where `sec` changes.
- A control per row, chosen by type and `render`. Readonly rows show text.
- Rows with another `p` (such as the log level) are left out.
- A row's error message is shown beside its control.
- Export downloads `settings.json`. Import posts a chosen file to `?import`
  and reports how many values were applied and skipped. Both are shown only to
  a session with `BB_ACCESS_BACKUP`.
- Restore defaults asks first, then posts `?reset` for the whole device. It
  leaves `config` rows and rows with no default (such as Wi-Fi) alone, and is
  shown only to a session with `BB_ACCESS_SETTINGS_ADMIN`.
- While the page is visible and the panel is open, it polls every 4 seconds.
  On a tab with a `live` row it fetches that tab; otherwise it asks `?rev=`.
  While any row is `busy`, it polls every second.
- It re-reads everything when the window regains focus, and re-reads what a
  write's `reload` names.

## Examples

- `examples/hello`: one `live` INT on its own tab. The LED switch on its page
  is the Device tab's.
- `examples/settings_tour`: every type and flag the panel can render, one idea
  per tab, with `INIT_DEFAULTS`. Read `main/settings_table.c` with the page
  open beside it; its README walks through the tabs.
- `examples/camera/main/camera_settings.c`: 22 sensor controls on one tab in
  six sections. It shows value mapping, refine hooks in both polarities,
  setters that call `bitbang_settings_invalidate`, `guest` rows, and
  `INIT_DEFAULTS` with two declared defaults.
