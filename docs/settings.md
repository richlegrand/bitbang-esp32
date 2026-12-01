# Settings

Every bitBang device has a settings page. Your firmware declares a table of
settings, each with a getter and a setter. BitBang renders the table in the
browser, checks every value against it, saves what is written to flash, and
puts it back at the next boot. You write no HTML and no JSON, and nothing on
the page has to be kept in step with the firmware.

This guide covers the `bitbang_settings` component
(`components/bitbang_settings/include/bitbang_settings.h`), the HTTP endpoint
it answers on, and the panel a page embeds. For the rest of the library see
[api.md](api.md). The log console, which also shows the log level control, is
in [console.md](console.md). Streams are in [streams.md](streams.md), and
firmware updates in [ota.md](ota.md).

## Contents

- [A first setting](#a-first-setting)
- [Declaring settings](#declaring-settings)
- [Setting types](#setting-types)
- [Getters, setters and errors](#getters-setters-and-errors)
- [Settings that change with conditions](#settings-that-change-with-conditions)
- [Registering a table](#registering-a-table)
- [Persistence](#persistence)
- [Using settings from code](#using-settings-from-code)
- [Log level and log pins](#log-level-and-log-pins)
- [The built-in Device tab](#the-built-in-device-tab)
- [The HTTP interface](#the-http-interface)
- [The settings panel in a page](#the-settings-panel-in-a-page)
- [Examples](#examples)

## A first setting

This is the table from `examples/hello`, slightly shortened. It has one switch
that drives an LED and one value that changes by itself.

```c
#include "bitbang_settings.h"

static bool s_led;

static bool led_get(void) { return s_led; }

static esp_err_t led_set(bool on, char *err, size_t errlen)
{
    s_led = on;
    gpio_set_level(LED_GPIO, on);
    return ESP_OK;
}

static long free_get(void)
{
    return (long) heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
}

static const bitbang_setting_t SETTINGS[] = {
    { .key = "led", .type = BITBANG_SETTING_BOOL, .group = "Hello",
      .name = "LED", .get_bool = led_get, .set_bool = led_set },
    /* No setter, so readonly. `live` because it moves on its own. */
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

The settings page now has a Hello tab with an LED checkbox and a free memory
readout. The LED state is saved and restored across reboots. Nothing else is
needed.

## Declaring settings

A setting is one `bitbang_setting_t`. Tables are normally `static const`
arrays. The registry keeps a pointer to your table rather than copying it, so
the table must outlive the call to register it.

Fields you do not set are zero or NULL, and zero is the right default for
almost all of them.

### Field reference

| Field | Type | Meaning |
|---|---|---|
| `key` | `const char *` | Names the setting in requests and in flash. Never shown. See [Keys](#keys). |
| `type` | `bitbang_setting_type_t` | One of the [setting types](#setting-types). |
| `group` | `const char *` | The tab label, used verbatim. |
| `panel` | `const char *` | Which panel renders the setting. NULL means the settings panel. The log level uses `"console"`, so it appears on the console instead. The setting is still written, saved, reset and exported like any other. |
| `section` | `const char *` | A heading inside the tab. A heading appears wherever this changes from the row before. NULL for no heading. |
| `name` | `const char *` | The label. NULL derives one from the key in the panel: `_` becomes a space and the first letter is capitalized. |
| `unit` | `const char *` | Shown beside the value, such as `"ms"` or `"bytes"`. |
| `render` | `const char *` | A rendering hint: `"slider"` for an INT, `"radio"` for an ENUM. NULL for the type's default control. |
| `hint` | `const char *` | One sentence saying what the setting does. The panel shows it as a tooltip and marks the label with a dotted underline. Use it only where the label does not explain itself. |
| `confirm` | `const char *` | ACTION only: a question asked before the action runs, in the panel in place of the button, with Yes and No. |
| `min`, `max`, `step` | `long` | INT only. The range is enforced when `min != max`. All zero means unbounded. `step` is sent to the page but not enforced. |
| `choices` | `const char *const *` | ENUM only. A NULL-terminated list of strings. |
| `maxlen` | `int` | STR only. The longest accepted value, in bytes. 0 means no limit. |
| `defval` | `const char *` | The default, written as text the way a caller would send it: `"12"`, `"true"`, `"VGA"`. NULL means "whatever this reads as at startup". See [Defaults](#defaults). |
| `secret` | `bool` | STR only. The panel shows a password field, and export leaves the value out. |
| `reboot` | `bool` | The change takes effect after a restart. The panel says "requires restart". Nothing is restarted for you; the Device tab's Restart (`device.restart`) is there for it. |
| `readonly` | `bool` | Not editable. A setting with no setter is readonly whatever this says. |
| `ro_reason` | `const char *` | Why it is readonly. Shown beside the value, and returned as the error when someone tries to write it. |
| `no_save` | `bool` | Do not keep this value across a reboot. See [Persistence](#persistence). |
| `live` | `bool` | The value changes without anyone writing it (uptime, free memory, an address). Tells the page to keep re-reading it. |
| `refine` | function | Adjusts how the setting looks right now. See [Settings that change with conditions](#settings-that-change-with-conditions). |
| `get_bool`, `set_bool` | functions | BOOL getter and setter. |
| `get_int`, `set_int` | functions | INT getter and setter. |
| `get_str`, `set_str` | functions | ENUM and STR getter and setter. |
| `run` | function | ACTION: the verb. |
| `get_pending_str` | function | STR only: a value written but not in force yet, or NULL when nothing is waiting. |

Only the getter and setter pair that matches `type` is used.

### Keys

- An application's keys contain no dot. The dot is reserved for bitBang's own
  components, whose keys look like `console.log_level` or `wifi.ssid`.
- A key is at most 15 characters, which is the NVS limit. A longer key still
  works on the page, but its value is not saved, and an error is logged.
- A key is what is saved, so renaming one loses its saved value.
- Two settings with the same key are an error. The registry logs it, and the
  one registered first wins. The later one cannot be reached.

## Setting types

| Type | Value on the wire | Getter / setter | Default control | Notes |
|---|---|---|---|---|
| `BITBANG_SETTING_BOOL` | `true` / `false` | `get_bool` / `set_bool` | Checkbox | |
| `BITBANG_SETTING_INT` | number | `get_int` / `set_int` | Number field. A slider with `render = "slider"` and a range. | Range checked before the setter runs. A non-integer is truncated to a `long`. |
| `BITBANG_SETTING_ENUM` | string, one of `choices` | `get_str` / `set_str` | Drop-down list. Radio buttons with `render = "radio"`. | Values are always the strings, never an index. |
| `BITBANG_SETTING_STR` | string | `get_str` / `set_str` | Text field. A password field with `secret`. | `maxlen` checked before the setter runs. |
| `BITBANG_SETTING_ACTION` | none | `run` | Button | No value, no default, never saved or exported. |

Any type with `readonly` set, or without a setter, renders as plain text. A
readonly bool reads as "on" or "off".

## Getters, setters and errors

A getter returns the current value. It runs every time the page asks for the
declaration, which can be every few seconds, so keep it cheap and do not log
from it.

A setter receives a value that has already passed the checks for its type:

- BOOL: the value is a JSON boolean.
- INT: the value is a number and, when `min != max`, inside `min..max`.
- ENUM: the value is one of the current `choices`.
- STR: the value is a string no longer than `maxlen`.

Anything else is the setter's job. To refuse, write a reason into `err` and
return an error code. The page shows that reason as it is, so make it say
what to do instead. From `examples/settings_tour`:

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

`BITBANG_SETTINGS_ERR_MAX` (96) is the buffer size the library passes in.

A setter may round or clamp what it was given. The reply to a write carries
the value read back from the getter, and the page shows that value. In the
tour, `interval` has `step = 100` and its setter rounds down, so 1150 comes
back as 1100.

Return `ESP_ERR_INVALID_STATE` when the value is fine but the moment is
wrong. The HTTP side answers that with 409 rather than 400.

### Mapping values in the getter and setter

The getter and setter are where a device's own representation is translated.
`examples/camera/main/camera_settings.c` does two kinds of this.

The sensor's JPEG quality is 4..63 with lower meaning better. The table
declares 1..60 with higher meaning better, and the setter flips it:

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
    if (s == NULL || s->set_quality(s, (int) (QUALITY_FLIP - v)) < 0) {
        snprintf(err, errlen, "the sensor refused it");
        return ESP_FAIL;
    }
    return ESP_OK;
}
```

The frame size is an ENUM whose names map to the driver's `framesize_t`
values in a table of its own. The register numbers never reach the page, so
a driver release that renumbers the enum changes nothing on the wire:

```c
static const struct { framesize_t value; const char *name; } FRAMESIZES[] = {
    { FRAMESIZE_QVGA, "QVGA" }, { FRAMESIZE_VGA, "VGA" }, { FRAMESIZE_UXGA, "UXGA" },
    /* ... */
};
static const char *FRAMESIZE_NAMES[FRAMESIZE_COUNT + 1];  /* filled at register time */
```

`choices` points at `FRAMESIZE_NAMES`, which the register function fills from
`FRAMESIZES` before calling `bitbang_settings_register`. The getter returns
`"unknown"` for a size not in the list. That name matches no default, so a
declared default is always applied in that case.

## Settings that change with conditions

A declaration is static. Some properties are not: a manual gain means nothing
while automatic gain is on, and a range may narrow in another mode. The
`refine` hook handles this.

### refine and the view

When the declaration is built, the library fills a `bitbang_setting_view_t`
from the table entry, passes it to `refine`, and sends what comes back. The
view holds only the properties a condition can move:

| View field | Meaning |
|---|---|
| `min`, `max`, `step` | The INT range right now. |
| `choices` | The ENUM choices right now. |
| `name`, `unit`, `render` | Label, unit and rendering hint right now. |
| `enabled` | Starts true. Set false to grey the control out. |
| `why` | The reason shown beside a disabled control. |
| `busy` | Something this started is still running and will end on its own. Implies disabled. The page shows it as waiting and checks back every second. |
| `visible` | Starts true. Set false to remove the row from the page. Prefer `enabled`. |

`group`, `section`, `hint` and the type are not in the view, so a hook cannot
move them.

From the camera example:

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

- It runs while the declaration is being built, under the settings lock. Keep
  it cheap, and do not write settings from it.
- Reading other settings' state is what it is for.
- Writes are checked against the refined range and choices, not the declared
  ones. In the tour, `quality_refine` lowers the maximum to 20 in eco mode, and
  a write of 40 is then refused.
- `enabled = false` is advice to the page, not a lock. A write to a disabled
  setting is still accepted and stored. This lets a manual gain be set while
  automatic gain is on, ready for when it is turned off, and lets a reset
  restore every row of a tab. A setting that must refuse returns
  `ESP_ERR_INVALID_STATE` from its own setter.
- A hook describes the range. It does not change values. If a narrowed range
  leaves the current value outside it, the setter that narrowed it should
  bring the value back in. The tour's `mode_set` does this with
  `bitbang_settings_set("quality", ...)`.

### Telling the page that other rows changed

When a setter changes what other settings look like, call
`bitbang_settings_invalidate` from inside it. The reply to that write then
tells the page to re-read:

```c
static esp_err_t agc_set_and_tell(bool v, char *err, size_t errlen)
{
    esp_err_t rc = agc_set(v, err, errlen);
    if (rc == ESP_OK) bitbang_settings_invalidate(NULL);
    return rc;
}
```

Pass a group name to re-read only that tab, or NULL to re-read everything.
NULL is the safe choice and costs one fetch. Call it after any nested
`bitbang_settings_set` calls in the same setter: each `bitbang_settings_set`
starts by clearing the request.

This is an optimization. The page also re-reads everything when its window
regains focus.

### Changes that finish later

`bitbang_settings_touch()` moves the version the page polls without any write
going through the settings module. Use it when a change completes after the
request that started it was answered. Wi-Fi's Apply answers at once and calls
this when the new network is committed or rolled back.

### Staged values

For a STR whose writes take effect only when an ACTION commits them, provide
`get_pending_str`. When it returns a value different from the getter's, the
page shows the pending value in the field and notes it as pending. The Wi-Fi
network and password rows work this way. For a secret, the note says only
"pending".

## Registering a table

```c
esp_err_t bitbang_settings_register(const bitbang_setting_t *settings,
                                    size_t count,
                                    bitbang_settings_init_t init);

esp_err_t bitbang_settings_register_component(const bitbang_setting_t *settings,
                                              size_t count,
                                              bitbang_settings_init_t init);
```

Applications use `bitbang_settings_register`. BitBang's own components use
`bitbang_settings_register_component`, whose keys are `<protocol>.<key>`.
Registering an undotted key as a component, or a dotted key as an
application, logs an error, but the setting is still registered.

Return values: `ESP_ERR_INVALID_ARG` for a NULL table or a count of 0, and
`ESP_ERR_NO_MEM` when eight tables are already registered or the lock cannot
be created. Otherwise `ESP_OK`. Problems with individual settings are logged,
never returned.

### What registration does

Three things, in this order:

1. Every saveable setting with no `defval` is read once. That reading becomes
   its default.
2. With `BITBANG_SETTINGS_INIT_DEFAULTS`, every setting with a `defval` and
   nothing saved is set to that default.
3. Every setting with a saved value has it applied.

Steps 2 and 3 are one pass, one decision per row:

- A saved value always wins, under either mode.
- With nothing saved, `INIT_DEFAULTS` uses the declared `defval`. A default
  read in step 1 is never applied, since it is already the value.
- If the getter already reports the wanted value, the setter is not called.
- Otherwise the value goes through the same checks and setter as a write from
  the page, and is saved like one.
- A value that is refused is logged with the reason, and the setting is left
  as it is.

The log names each value it applies, with lines like these:

```
I (812) bb_persist: framesize: default VGA (was unknown)
I (815) bb_persist: quality: restored 40 (was 52)
W (816) bb_persist: interval: saved value "50" refused: out of range, 100 to 10000
I (818) bb_persist: 22 defaults read, 1 restored, 1 set to a default (some refused, above)
```

Because reading comes first, "Restore defaults" always goes back to the state
the device started in, however many times it has been configured since.

### Init modes

| Mode | What happens with nothing saved | Use it when |
|---|---|---|
| `BITBANG_SETTINGS_INIT_AS_FOUND` | No setter runs. The table takes what the getters report. | Something else has already put the hardware in a known state, and the table is a window onto it. |
| `BITBANG_SETTINGS_INIT_DEFAULTS` | Every setting with a `defval` is set to it, unless it is already there. | The table is the authority on how the device comes up. Usually the right choice when a table bothers to declare defaults. |

With `INIT_DEFAULTS`, a setter runs at startup wherever the value differs. If
that setter does real work, such as reprogramming a camera sensor, that work
happens at boot. A default the hardware cannot reach fails there and is
logged.

### Defaults

The default of a setting is its `defval`, or failing that the value it read
as in step 1. From outside the module the two are the same: the page shows
either, and reset applies either.

So a table only writes `defval` when it wants a default other than the value
the device comes up with. The camera table declares defaults only for
`framesize` and `quality`. The other 22 rows take theirs from the sensor at
registration.

A readonly setting and an ACTION have no default. Neither does a setting that
is not saveable (see below) and declares no `defval`.

A `defval` is parsed as the setting's type: for BOOL, `"true"` or `"1"` is
true and anything else is false; for INT, it is read with `strtol`. A default
that does not fit its own declaration is refused at the first boot, or when
someone resets it.

### When to register

Register when the thing being configured is ready to be read and written. For
a camera, that is after `esp_camera_init`. Before that, every getter answers
for a sensor nobody has programmed, and those answers would become the
defaults.

Register before `bitbang_start`, so the table is there before a browser can
ask for it. If a setter drives a pin, configure the pin first: registration
applies the saved value through the setter.

### Tab order

Tabs appear in the order of their first row in the registered tables, and
tables in registration order. Rows within a tab keep the table's order. Nothing
is sorted.

BitBang's own tables (the Device tab, and the Wi-Fi rows on it) are registered
inside `bitbang_start`. A table registered before `bitbang_start`, as all the
examples do, therefore comes before the Device tab.

A table registered while `cfg.settings` is false still works. That flag only
stops bitBang registering its own tables.

## Persistence

Every writable setting is saved unless its table says `no_save`. Three kinds
are never saved, whatever the table says:

- a readonly setting, or one with no setter;
- an ACTION;
- a `live` setting.

A setting also needs a getter to be saved, since the saved value is read back
from it after the setter accepts a write.

Use `no_save` for a value whose owner keeps it somewhere of its own, for a
secret the owner wants to store elsewhere, or for something meant for this
session only. The Wi-Fi network and password are `no_save`, because the Wi-Fi
code stores them itself once a network has worked.

### Where values are kept

Values are stored in NVS as strings, in the same text form as `defval`.

| Key | NVS namespace | NVS key |
|---|---|---|
| `quality` (application) | `bb_settings` | `quality` |
| `console.log_level` (component) | `bb_console` | `log_level` |
| `wifi.ssid` (component) | `bb_wifi` | `ssid` |

Limits, from NVS:

- An application key is at most 15 characters.
- A component key's protocol is at most 12 characters, and the part after the
  dot at most 15. The protocol may not be `settings`.
- A saved value is at most 31 characters. A longer value is logged
  ("value too long to keep") and not saved. It is never truncated.

A key that breaks these rules works on the page but is never saved, and an
error is logged at registration.

`bitbang_init` runs `nvs_flash_init` but does not erase NVS. The examples
erase and re-initialize it themselves when `nvs_flash_init` reports
`ESP_ERR_NVS_NO_FREE_PAGES` or `ESP_ERR_NVS_NEW_VERSION_FOUND`.

### When values are written

A successful write marks the setting. A timer writes all marked settings to
flash 1.5 seconds after the last write. Each new write restarts the timer, so a
dragged slider costs one flash write when it is let go, not one per step. If
the timer cannot be armed, the value is written at once.

So the newest value can be in the device but not yet in flash for up to 1.5
seconds. Call `bitbang_settings_flush()` before ending that window on purpose:
a restart, a partition switch, a power-down the device can see coming.

```c
bitbang_settings_flush();
esp_restart();
```

A failure to write flash is logged and otherwise ignored. The device keeps
working with the values it has.

## Using settings from code

The registry works whether or not the settings page is served. All writes
from code go through the same checks as writes from the page.

### bitbang_settings_set

```c
esp_err_t bitbang_settings_set(const char *key, const cJSON *value,
                               char *err, size_t errlen);
```

Sets one setting of any type. The value is a cJSON item of the setting's
type. For an ACTION, pass NULL and the action runs.

| Returns | When |
|---|---|
| `ESP_OK` | The setter accepted the value. It is saved like a write from the page. |
| `ESP_ERR_NOT_FOUND` | No such key. |
| `ESP_ERR_NOT_SUPPORTED` | The setting is readonly. |
| `ESP_ERR_INVALID_ARG` | The value does not fit the declaration: wrong type, out of range, not a choice, too long. |
| anything else | Whatever the setter returned. |

`err` receives the reason: "expected a number", "out of range, 1 to 63",
"not one of the choices", or the setter's own message.

From the tour, a helper that a setter uses to change another setting:

```c
static void set_int(const char *key, long v)
{
    char err[BITBANG_SETTINGS_ERR_MAX];
    cJSON *n = cJSON_CreateNumber((double) v);
    if (bitbang_settings_set(key, n, err, sizeof(err)) != ESP_OK) {
        ESP_LOGW(TAG, "%s = %ld refused: %s", key, v, err);
    }
    cJSON_Delete(n);
}
```

A setter calling `bitbang_settings_set` is safe: the lock is recursive. Use it
rather than writing another setting's variable directly, or the change is not
checked, not saved, and not seen by the page's version counter.

### bitbang_settings_get

```c
cJSON *bitbang_settings_get(const char *key);
```

Returns the current value in its own type, or NULL for an unknown key or an
ACTION. Free it with `cJSON_Delete`. This is for reading a setting you did
not declare. The tour's `/state` handler uses it to read values by key:

```c
cJSON *v = bitbang_settings_get("label");
const char *label = cJSON_GetStringValue(v);
/* ... */
cJSON_Delete(v);
```

### bitbang_settings_reset

```c
esp_err_t bitbang_settings_reset(const char *key, const char *group);
```

| Call | Resets |
|---|---|
| `(key, NULL)` | That one setting. |
| `(NULL, group)` | Every setting with a default on that tab. |
| `(NULL, NULL)` | Every setting with a default. |

Each reset goes through the normal write path, so the setter runs and the
value is saved. What the device comes up with next boot is what the reset put
there.

For one key: `ESP_OK`, `ESP_ERR_NOT_FOUND`, `ESP_ERR_INVALID_STATE` when the
setting has no default, or whatever refused it. For a group or everything:
always `ESP_OK`. Each refusal is logged and the rest continue.

### Export and import

```c
cJSON *bitbang_settings_export(void);
esp_err_t bitbang_settings_import(const cJSON *doc, int *applied, int *skipped);
```

Export returns every setting's current value as a flat object, which the
caller frees:

```json
{ "framesize": "VGA", "quality": 52, "hmirror": false, "device.ip": "192.168.1.40" }
```

It includes readonly values, as a record. It leaves out actions, and always
leaves out secrets.

Import applies a document like that one. It walks the declarations in
registration order, not the document's order, so a table controls the
sequence when one setting affects what another accepts. It never fails as a
whole:

- an ACTION named in the document is skipped and never run;
- a readonly key is expected and not counted;
- a key that is unknown, or a value that is refused, counts as skipped and is
  logged;
- a key the document does not mention is left as it is.

It returns `ESP_ERR_INVALID_ARG` only when `doc` is not a JSON object. To reach
a known state, reset first and then import.

## Log level and log pins

BitBang's built-in table has one writable setting: `console.log_level`, an
ENUM with the choices `none`, `error`, `warn`, `info`, `debug` and `verbose`.
Its default is the build's `CONFIG_LOG_DEFAULT_LEVEL`. It belongs to the
Device group but has `panel = "console"`, so it is drawn on the console, not
the settings panel (see [console.md](console.md)). It is saved like any other
setting.

Its setter calls `esp_log_level_set("*", level)`, which changes every tag.
This is the runtime level only. Messages above `CONFIG_LOG_MAXIMUM_LEVEL` were
compiled out and cannot be turned on.

Because `"*"` overwrites every per-tag level, a tag you quietened at boot
would come back as soon as someone raises the level. Pin it instead:

```c
esp_err_t bitbang_settings_log_pin(const char *tag, int ceiling);
```

- The tag is held at or below `ceiling`, such as `ESP_LOG_WARN`, now and after
  every later change of the log level.
- A pin only ever lowers a tag. The tag's level is the lower of the ceiling
  and the current global level.
- Pinning a tag again moves its ceiling.
- A negative ceiling lifts the pin and returns the tag to the global level.
  Lifting a tag that is not pinned returns `ESP_ERR_NOT_FOUND`.
- Up to eight tags can be pinned. A ninth returns `ESP_ERR_NO_MEM`.
- The tag string is kept by reference, so pass a string literal or other
  string that lives forever.

BitBang pins `kvs_webrtc` to warn in `bitbang_start` (unless
`CONFIG_BITBANG_KVS_DEBUG_LOG` is set), because it logs two lines per
data-channel message. It also pins `QRCODE` to warn when it draws the QR code.
To get the `kvs_webrtc` lines back:

```c
bitbang_settings_log_pin("kvs_webrtc", -1);
```

## The built-in Device tab

`bitbang_start` registers bitBang's own table, and on the owned Wi-Fi path the
Wi-Fi table, all in a group called Device. With `cfg.settings = false`,
neither is registered. The board's LED (`led.pin`, `led.active_low`,
`led.open_drain`, `led.on`) is there too unless `cfg.led = false`, for a
program that drives the pins itself.

| Key | Shows | Notes |
|---|---|---|
| `device.url` | URL | The device's full URL with its access code, as the boot log prints it. |
| `device.ip` | IP address | Empty until DHCP answers. Live. |
| `wifi.network` | Wi-Fi network | The network connected now, "not connected", or "not on Wi-Fi". Live. |
| `wifi.rssi` | Signal, dBm | Live. Hidden while not associated. |
| `wifi.channel` | Channel | Live. Hidden while not associated. |
| `device.server` | Signaling server | `CONFIG_BITBANG_SERVER`. |
| `device.uptime` | Uptime | Since boot: "42 s", "12 min", "3 h 12 min", "2 d 5 h". Live. |
| `device.mem_internal` | Internal RAM | "N KB free of M KB". Live. |
| `device.mem_psram` | PSRAM | The same, for PSRAM. Live. |
| `device.restart` | Restart | An action, with a confirmation: writes out every setting (`bitbang_settings_flush`) and restarts half a second after answering. How a `reboot` setting takes effect. |
| `console.log_level` | Log level | Drawn on the console, not here. |

All of these but the log level and Restart are readonly. On the owned Wi-Fi path (no
`cfg.netif`), the Wi-Fi component adds a Wi-Fi section to the same tab:
Network and Password (staged STR rows, `no_save`), an Apply and reconnect
action with a confirmation, and a Last change row that appears when an Apply
has failed. Wi-Fi provisioning itself is outside this guide.

No row the settings panel draws on the Device tab has a default, so the panel
shows no Restore defaults button there.

## The HTTP interface

The settings module answers on `/__bitbang/settings` (`BITBANG_SETTINGS_PATH`).
Everything under `/__bitbang/` is answered by bitBang before a request is
considered for your own server, so a sketch cannot shadow it, and it works
with `cfg.bridge = false`. The work is done by `bitbang_settings_handle`; the
`bitbang_httpd` component calls it and sends the result as
`application/json`.

You do not need any of this to use the panel. It is here for tools,
terminal clients, and anyone debugging the wire.

### Requests

| Request | Answer |
|---|---|
| `GET /__bitbang/settings` | `{"rev":47,"settings":[...]}`, the whole declaration. |
| `GET ?rev=47` | `{"rev":47}` when nothing has been written since version 47. The whole declaration when something has. |
| `GET ?g=Camera` | The declaration for that tab only, with the global `rev`. |
| `GET ?export` | The export document. |
| `POST` with `{"k":"quality","v":40}` | A write. See below. |
| `POST` with `{"k":"beep"}` | Runs an action. |
| `POST ?reset&g=Camera` | Resets that tab (no `g` resets everything). No body. Answers with the re-read declaration for the group. |
| `POST ?import` with an export document | `{"applied":N,"skipped":M}`. |

Any other method gets 405. `g` takes `+` and `%XX` escapes.

### The version

`rev` is a counter that moves on every successful write, by any path: the
page, `bitbang_settings_set`, reset, import, or restore at boot. It also moves
on `bitbang_settings_touch`. A poller sends the `rev` it has and gets back only
`{"rev":N}` most of the time, without the device calling a single getter.

The counter says nothing about `live` values, which change with nobody
writing them. A client that wants those current fetches their group.

A device that restarts counts from zero again.

### Declaration entries

Each entry in `settings` has only the keys that apply to it.

| Key | From | Meaning |
|---|---|---|
| `k` | `key` | The key. |
| `t` | `type` | `bool`, `int`, `enum`, `str` or `action`. |
| `g` | `group` | Tab. |
| `p` | `panel` | Panel that renders it, when not the settings panel. |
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
| `ro` | readonly | `ro_reason` as a string, or `true`. |

A secret's value is sent in `v` like any other string. The panel masks it in
a password field. Only export leaves it out.

### Write replies

A successful write answers 200 with:

```json
{"k":"quality","v":40,"rev":48}
```

- `v` is the value read back after the setter ran, which may differ from what
  was sent.
- `pv` appears for a staged STR, as in the declaration.
- For an action, `busy` (and `why`) appear when its `refine` hook reports it
  still running.
- `reload` appears when the setter called `bitbang_settings_invalidate`: a
  group name, or `true` for everything.

A refused write answers with `{"k":"quality","error":"out of range, 1 to 60"}`
and a status:

| Status | Cause |
|---|---|
| 400 | No `k`, no body, a body that is not JSON, or a value that does not fit (`ESP_ERR_INVALID_ARG`). Also any other setter error that came with a message. |
| 403 | The setting is readonly. |
| 404 | No such key. |
| 409 | The setter returned `ESP_ERR_INVALID_STATE`. |
| 500 | A setter error with no message, or out of memory. |

## The settings panel in a page

The settings panel is served by the bitBang server, not the device. It
renders whatever the device declares and knows no keys of its own.

### The standalone page

Every device has a standalone settings page at:

```
https://<server>/<uid>#<code>/*settings
```

The settings tour prints this link when it registers. From a page the device
serves, a plain relative link reaches it, as in `examples/hello`:

```html
<a href="/*settings">Settings</a>
```

### Embedding the panel in your own page

Add one element and the bitBang loader script:

```html
<div id=side data-bitbang-page=settings data-bitbang-collapsible></div>
...
<script src=/__bitbang__/bitbang.js></script>
```

`bitbang.js` sees the element, loads the panel, and mounts it in a shadow
root inside the element. Do not load `settings-panel.js` by name; the loader
is the stable interface.

Or as a drawer, closed until a button of the page's opens it, which needs no
layout from the page at all:

```html
<button data-bitbang-open=settings></button>
<div data-bitbang-page=settings data-bitbang-drawer></div>
```

The empty button gets bitBang's gear; give it words of your own and it keeps
them.

Attributes on the element:

| Attribute | Effect |
|---|---|
| `data-bitbang-page=settings` | Mount the settings panel here. |
| `data-bitbang-collapsible` | Add a Hide button that folds the panel to a narrow strip. Use it when the panel is a column beside something worth seeing. The folded state is remembered per page in the browser. |
| `data-bitbang-drawer` | Instead of a column: a drawer over the page's left edge, closed until opened, so the page keeps its whole width and nothing in it moves. A pin and Close in its top row; the pin docks it beside the page (remembered per page in the browser), and on a phone it is a full-width sheet. Esc closes it. |
| `data-bitbang-open="settings"` | On any button of the page's own: opens and closes the drawer. Left empty, it gets the gear. A page with a drawer and no such button gets a gear in the top left corner. |
| `data-bitbang-omit="actions"` | Leave out the Export and Import buttons. |

Embedded, the panel has no "Settings" heading of its own, and no padding or
width cap: your layout decides the column. While folded, the element carries
the attribute `data-bb-collapsed`, so your CSS can give the width back:

```css
#side { width: 320px; }
#side[data-bb-collapsed] { width: auto; }
```

The panel's styles are isolated in the shadow root. Two things reach in. A
`font-size` set on the element overrides the panel's 15px, and the panel sizes
itself in em, so it scales. And these CSS custom properties can be set on the
element or above it: `--accent`, `--dim`, `--line`, `--bad`, `--ok` and
`--font`.

### What the panel does

- One tab per group, in the device's order. A single group shows no tab bar.
- Section headings where `sec` changes.
- A control per row, chosen by type and `render`. Readonly rows show text.
- Rows with another `p` (such as the log level) are left out.
- A Restore defaults button at the foot of a tab that has at least one row
  with a default. It asks first, then posts `?reset&g=<tab>`.
- Export downloads `settings.json`. Import posts a chosen file to `?import`
  and reports how many values were applied and skipped.
- A write's error message is shown beside the control.
- While the page is visible and the panel is not folded, it polls every 4
  seconds. On a tab with a `live` row it fetches that tab; otherwise it asks
  `?rev=` and usually gets back a dozen bytes. While any row is `busy`, it
  polls every second.
- It re-reads everything when the window regains focus, and re-reads what a
  write's `reload` names.
- It never overwrites a field someone is typing in.

The standalone page also accepts `?src=<url>` to render a saved declaration
from elsewhere.

## Examples

- `examples/hello`: the smallest useful table. One BOOL that drives a GPIO,
  disabled through `refine` when no pin is configured, and one `live` INT.
- `examples/settings_tour`: every type and flag the panel can render, one
  idea per tab. Read `main/settings_table.c` with the page open beside it.
  Its README walks through the tabs.
- `examples/camera/main/camera_settings.c`: a real table of 24 sensor
  controls on one tab with six sections. It shows value mapping (quality,
  frame size, white balance), refine hooks in both polarities, setters that
  call `bitbang_settings_invalidate`, and `INIT_DEFAULTS` with only two
  declared defaults.
