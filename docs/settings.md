# Settings

Every bitBang device has a settings page. Your firmware declares a table of
settings, each with a getter and a setter, and bitBang renders it in the
browser, checks every write against the declaration, saves the value to NVS
and puts it back at the next boot. You write no HTML and no JSON.

Add `/*settings` to a device's link to open its settings page, or put the
panel in your own page ([Embedding the panel](#embedding-the-panel)).

The page fetches the tables from the device as JSON, called the
**declaration**: every row the browser may see, with its label, type, range
and current value. Each time the page fetches it, bitBang calls each row's
getter for the current value.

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
    /* ... GPIO setup ... */
    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(bitbang_init(&cfg));
    httpd_handle_t page = page_start();   /* the app's esp_http_server */
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));
    ESP_ERROR_CHECK(bitbang_start(page));
}
```

Each row of `SETTINGS` is one setting. The settings page gets a Hello tab
(the rows' `group`) with a Relay checkbox and a free memory readout. The
relay's row has a getter and a setter, so it's editable, and bitBang saves
its value, so the relay's state survives a reboot. The free memory row has
only a getter, so it's readonly. `page_start()` starts the app's own web
server, as in [the hello example](api.md#the-hello-example), which registers
the same free memory row.

## Declaring settings

A setting is one `bitbang_setting_t`, and an app registers an array of them,
a table, with `bitbang_settings_register` ([Registering a table](#registering-a-table)).
bitBang keeps a pointer to the table rather than a copy, so the table must
outlive the call to `bitbang_settings_register` (it is normally `static
const`). Fields you leave out are zero or NULL, which is the right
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

The getters and setters have these types, one pair per value type:

```c
bool        (*get_bool)(void);
esp_err_t   (*set_bool)(bool v, char *err, size_t errlen);
long        (*get_int)(void);
esp_err_t   (*set_int)(long v, char *err, size_t errlen);
const char *(*get_str)(void);                               /* ENUM and STR */
esp_err_t   (*set_str)(const char *v, char *err, size_t errlen);
esp_err_t   (*run)(char *err, size_t errlen);               /* ACTION */
```

A setter returns `ESP_OK` to accept the value, or writes a reason into `err`
and returns an error to refuse it ([below](#getters-setters-and-errors)). bitBang
copies the string a `get_str` returns as soon as it gets it, so a static
buffer is fine; NULL is treated as no value.

## Getters, setters and errors

A getter runs every time the page fetches the declaration, which can be every
few seconds, so keep getters cheap and don't log from them.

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

`err` is a buffer of `BITBANG_SETTINGS_ERR_MAX` (96) bytes.

A setter returns `ESP_ERR_INVALID_STATE` when the value is fine but the
moment is wrong; the page's write is then answered 409 rather than 400.

A setter may round or clamp. The reply to a write carries the value read back
from the getter, and the page shows that. In the tour, `interval` has
`step = 100` and its setter rounds down, so 1150 comes back as 1100.

### Mapping values

The getter and setter are where the device's own representation is
translated. The camera's sensor takes JPEG quality as 4..63, lower meaning
better; `examples/camera/main/camera_settings.c` declares 1..60, higher
meaning better, and flips it in both directions:

```c
/* s is the camera sensor, from esp_camera_sensor_get() */
static long quality_get(void) { return 64 - (long) s->status.quality; }
/* and quality_set calls s->set_quality(s, 64 - v) */
```

Its frame size is an ENUM whose names map to the driver's `framesize_t`, so
the driver's numbers never reach the page.

## Settings that change with conditions

A manual gain means nothing while automatic gain is on, and a range may
narrow in another mode. A row's `refine` field expresses this: a function,
`void (*refine)(bitbang_setting_view_t *v)`, that adjusts how the row looks
right now. Each time bitBang builds the declaration, it fills a
`bitbang_setting_view_t` from the row's table entry, passes it to the row's
`refine`, and sends what comes back:

| View field | Meaning |
|---|---|
| `min`, `max`, `step` | The INT range now. |
| `choices` | The ENUM choices now. |
| `name`, `unit`, `render` | Label, unit and rendering hint now. |
| `enabled` | Starts true. Set false to grey the control out. |
| `why` | The reason shown beside a disabled control. |
| `busy` | Something this started is still running and will end on its own. Implies disabled; the page shows it as waiting and checks back every second. |
| `visible` | Starts true. Set false to remove the row. Prefer `enabled`. |

A `refine` function can't change `group`, `section`, `hint` or the type.
From the camera example, the manual gain row greys itself out while automatic
gain is on:

```c
static void agc_gain_refine(bitbang_setting_view_t *v)
{
    if (agc_get()) {
        v->enabled = false;
        v->why = "automatic gain is on";
    }
}
```

Rules for a `refine` function:

- It runs under the settings registry's lock while the declaration is built, and again
  before each write. Keep it cheap and don't write settings from it. Reading
  other settings' state is what it is for.
- Writes are checked against the refined range and choices. In the tour,
  `quality_refine` lowers the maximum to 20 in eco mode, and a write of 40 is
  then refused.
- `enabled = false` is advice to the page, not a lock. A write to a disabled
  setting is accepted and stored, so a manual gain can be set while automatic
  gain is on, and a reset can restore every row. A setting that must refuse
  returns `ESP_ERR_INVALID_STATE` from its setter.
- A `refine` function describes the range; it doesn't change values. If a narrowed range
  leaves the current value outside it, the setter that narrowed it should
  bring the value back in, as the tour's `mode_set` does with
  `bitbang_settings_set("quality", ...)`.

### Telling the page that other rows changed

```c
void bitbang_settings_invalidate(const char *group);
```

When a setter changes how other settings look (through their `refine`
functions), it calls `bitbang_settings_invalidate` before returning, and the
reply to that write tells the page to re-read those rows:

```c
static esp_err_t agc_set_and_tell(bool v, char *err, size_t errlen)
{
    esp_err_t rc = agc_set(v, err, errlen);
    if (rc == ESP_OK) bitbang_settings_invalidate(NULL);
    return rc;
}
```

`group` names the tab to re-read, or NULL for every tab (one fetch, and
always right). If the setter also calls `bitbang_settings_set`, call
`bitbang_settings_invalidate` after it, because each `bitbang_settings_set`
clears a pending invalidate. `bitbang_settings_invalidate` only makes the
refresh immediate; the page also re-reads everything when its window regains
focus.

### Changes that finish later

```c
void bitbang_settings_touch(void);
```

The page polls a version number, `rev`, and re-reads the declaration when it
changes ([Requests](#requests)). Every successful write moves `rev`.
`bitbang_settings_touch` moves it without a write. Use it when a change
completes after the write that started it was answered. Wi-Fi's "Apply and
reconnect" answers at once, and calls `bitbang_settings_touch` when the new
network is committed or rolled back.

### Staged values

For a STR whose writes take effect only when an ACTION commits them, give
the row a `get_pending_str` function, `const char *(*get_pending_str)(void)`,
which returns the value written but not yet in force, or NULL. While it
returns something different from the row's getter, the
page shows the pending value in the field and marks it pending (just
"pending" for a secret). The Wi-Fi network and password work this way.

## Access

Each browser session has a permission mask from the link it came in on (see
[The device's links](api.md#the-devices-links)). The owner link has every
bit. The share link can read the settings page and change only rows marked
`guest`. [The bits](api.md#access-bits) are in `bitbang_access.h`.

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

`settings` is the table, `count` the number of rows in it, and `init` what
happens to rows with nothing saved ([Init modes](#init-modes)).

Applications use `bitbang_settings_register`.
`bitbang_settings_register_component` is for bitBang's components, whose keys
are `<protocol>.<key>`. Registering a dotted key with the first, or an
undotted one with the second, logs an error but registers the setting anyway.

Both functions return `ESP_ERR_INVALID_ARG` for a NULL table or a count of 0,
and `ESP_ERR_NO_MEM` when eight tables are already registered (bitBang's own
use up to three) or the registry's lock can't be created. Problems with individual settings
are logged, never returned.

### What registration does

`bitbang_settings_register` does, in order:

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

A setting's default is its `defval`, or failing that the value its getter
returned at registration. The page and reset treat the two the same, so write `defval`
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

`bitbang_init` never erases NVS. The examples call `bitbang_nvs_init` first,
which erases and re-initializes it when `nvs_flash_init` reports
`ESP_ERR_NVS_NO_FREE_PAGES` or `ESP_ERR_NVS_NEW_VERSION_FOUND`.

### When values are written

A successful write marks the setting, and a timer writes all marked settings
to flash 1.5 seconds after the last write. A dragged slider costs one flash
write, not one per step. If the timer can't be armed, the value is written at
once.

```c
void bitbang_settings_flush(void);
```

`bitbang_settings_flush` writes every marked setting now. Call it before
anything that would lose that last 1.5 seconds, such as `esp_restart()`, a partition switch, or a power-down the
device can see coming. A failed flash write is logged and otherwise ignored.

## Using settings from code

An app can read and write any setting from C, its own or bitBang's. This
works whether or not the settings page is served, and a write from code goes
through the same checks as a write from the page.

### bitbang_settings_set

```c
esp_err_t bitbang_settings_set(const char *key, const cJSON *value,
                               char *err, size_t errlen);
```

`bitbang_settings_set` sets the setting named `key` to `value`, a cJSON item
of the setting's type. For an ACTION, pass NULL as `value`, and the action
runs. A successful write is saved like one from the page.

```c
cJSON *v = cJSON_CreateNumber(40);
char err[BITBANG_SETTINGS_ERR_MAX];
if (bitbang_settings_set("quality", v, err, sizeof err) != ESP_OK) {
    ESP_LOGW(TAG, "quality: %s", err);
}
cJSON_Delete(v);
```

| `bitbang_settings_set` returns | When |
|---|---|
| `ESP_OK` | The setter accepted the value. |
| `ESP_ERR_NOT_FOUND` | No such key. |
| `ESP_ERR_NOT_SUPPORTED` | The setting is readonly. |
| `ESP_ERR_INVALID_ARG` | The value doesn't fit the declaration (wrong type, out of range, not a choice, too long), or `key` is NULL. |
| anything else | Whatever the setter returned. |

`err` receives the reason, such as "expected a number", "out of range, 1 to
63", or the setter's own message. The tour's `set_int` and `set_str` helpers
in `main/settings_table.c` wrap it.

Calling `bitbang_settings_set` from a setter is safe, since the registry's
lock is recursive. Use it rather
than writing another setting's variable directly, or the change isn't
checked, saved, or seen by the page.

### bitbang_settings_get

```c
cJSON *bitbang_settings_get(const char *key);
```

`bitbang_settings_get` returns the current value of the setting named `key`,
as a cJSON item of its type, or NULL for an unknown key or an ACTION. The
caller frees it with `cJSON_Delete`. It is for reading a setting you didn't
declare yourself, such as `console.log_level`.

### bitbang_settings_reset

```c
esp_err_t bitbang_settings_reset(const char *key, const char *group);
```

`bitbang_settings_reset` sets settings back to their defaults
([Defaults](#defaults)). Which ones depends on the arguments:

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

### bitbang_settings_preset

```c
esp_err_t bitbang_settings_preset(const char *key, const cJSON *value,
                                  char *err, size_t errlen);
```

`bitbang_settings_preset` sets a setting that may not be registered yet. For a
registered key it is `bitbang_settings_set`. Otherwise it stores the value (a
bool, a whole number or a string) and the setting starts from it when its
table registers, checked then like any saved value. It returns
`ESP_ERR_INVALID_ARG` for a value or key that can't be kept, with `err` saying
why, and `ESP_FAIL` when storing failed. The serial setup commands use it to
set `led.pin` and the like before the app has registered anything.

### Export and import

```c
cJSON *bitbang_settings_export(void);
esp_err_t bitbang_settings_import(const cJSON *doc, int *applied, int *skipped);
```

`bitbang_settings_export` returns the current values as a flat cJSON object,
which the caller frees:

```json
{ "framesize": "VGA", "quality": 52, "hmirror": false, "device.server": "bitba.ng" }
```

It includes readonly values, as a record. It leaves out actions, secrets,
`no_save` settings and `live` settings, so nothing about Wi-Fi is in it.

`bitbang_settings_import` applies such a document in registration order, not the document's
order, so a table controls the sequence when one setting affects what another
accepts. It never fails as a whole:

- an ACTION named in the document is never run;
- a readonly key is expected and not counted;
- an unknown key or a refused value counts as skipped, and a refusal is
  logged;
- a key the document doesn't mention is left as it is.

It writes the counts into `*applied` and `*skipped`, either of which may be
NULL. `bitbang_settings_import` returns `ESP_ERR_INVALID_ARG` only when `doc`
isn't a JSON object. To reach a known state, reset first and then
import.

## Log level and log pins

`console.log_level` is an ENUM with the choices `none`, `error`, `warn`,
`info`, `debug` and `verbose`, defaulting to the build's
`CONFIG_LOG_DEFAULT_LEVEL`. It is in the Device group with
`panel = "console"`, so it is drawn on the console; with `BITBANG_CONSOLE`
off it appears on the Device tab instead. It is saved like any other setting.

The `console.log_level` setter calls `esp_log_level_set("*", level)`. That is the runtime level
only; messages above `CONFIG_LOG_MAXIMUM_LEVEL` were compiled out. Because
`"*"` overwrites every per-tag level, a tag you quietened at boot would come
back the next time someone changes the level. Pin it instead:

```c
esp_err_t bitbang_settings_log_pin(const char *tag, int ceiling);
```

`bitbang_settings_log_pin` pins the log tag `tag`:

- The tag is held at or below the level `ceiling`, such as `ESP_LOG_WARN`,
  now and after every later change of the log level. Its level is the lower
  of the ceiling and the global level.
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
| `device.url` | Shareable link, no admin | The share link, with a copy button. Seen only with `BB_ACCESS_CODES` (the owner link). Empty and greyed while the share link is off. |
| `device.share` | Share link | On or off, seen and changed only with `BB_ACCESS_CODES`. Off closes the sessions that came in on the share link and refuses it until it's on again; the link itself stays the same. Saved. Absent when `CONFIG_BITBANG_SHARE_LINK` is off. |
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

`rev` is the settings version. It moves on every successful write by any
path (the page, `bitbang_settings_set`, reset, import, restore at boot) and
on `bitbang_settings_touch`, and starts from zero at each boot. It doesn't
move for `live` values. Any method other than GET and POST gets 405. `g`
accepts `+` and `%XX` escapes. A session
without `BB_ACCESS_SETTINGS_READ` gets 403 for everything, and the
declaration holds only the rows the session may see (see [Access](#access)).

### Declaration entries

The declaration is an array with one object per row the session may see,
using short keys (`k` key, `t` type, `g` group, `v` value, `d` default,
`o` choices, `ro` readonly, ...), each present only when it applies. The
code that builds it, in `bitbang_settings.c`, is the reference. A secret's
value is sent in `v` like any other string; the panel masks it, and only
export leaves it out.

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

The settings panel is the browser code that draws the settings page. It
renders whatever the device's declaration holds, and knows no keys of its
own.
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
element. Load it this way rather than by the panel's file name. The panel can
also be a drawer, closed until a button opens it:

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

- One tab per group, in the device's order, with section headings. A single
  group shows no tab bar. Rows with another `panel` (such as the log level)
  are left out.
- Export and Import are shown only to a session with `BB_ACCESS_BACKUP`, and
  Restore defaults only with `BB_ACCESS_SETTINGS_ADMIN`. Restore defaults
  leaves `config` rows and rows with no default (such as Wi-Fi) alone.
- `live` rows refresh on their own, and a write's `reload` re-reads the rows
  it names ([Write replies](#write-replies)).

## Examples

- `examples/hello`: a `live` INT and the board's LED (its pin, polarity and a
  switch), on a tab of its own. The pin is a `config` INT the web installer
  presets from the board's profile.
- `examples/settings_tour`: every type and flag the panel can render, one idea
  per tab, with `INIT_DEFAULTS`. Read `main/settings_table.c` with the page
  open beside it; its README walks through the tabs.
- `examples/camera/main/camera_settings.c`: 22 sensor controls on one tab in
  six sections. It shows value mapping, refine hooks in both polarities,
  setters that call `bitbang_settings_invalidate`, `guest` rows, and
  `INIT_DEFAULTS` with two declared defaults.
