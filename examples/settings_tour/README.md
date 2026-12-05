# settings_tour

Every kind of setting bitBang can put on a device's settings page, each with a
note saying how it was declared. Read `main/settings_table.c` with the page
open beside it: the file goes in the same order as the tabs.

A settings page comes with every bitBang device. Your sketch declares a table
of settings, each with a getter and a setter, and bitBang renders it, checks
values against it, and saves what is written to flash. No HTML, no JSON, and
nothing to keep in step between the device and the page.

This is also the device the settings page is tested against, so it declares
every case the page can render.

## Build and flash

    idf.py build flash monitor

For Wi-Fi, either put your network in `sdkconfig.defaults.local`:

    cp sdkconfig.defaults.local.example sdkconfig.defaults.local
    $EDITOR sdkconfig.defaults.local

or leave it out. With no network to join, the device opens an access point
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

## Opening it

The device prints its owner and share links in a box when it registers, with
a QR code of the owner link the first time after each boot, then a reminder
of where the standalone settings page is:

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+
    I (7865) settings_tour:   settings:  the owner link, plus /*settings

Take the tour with the owner link, which sees and changes everything. Then
open the share link beside it, for what a guest gets. A setting is the
owner's unless its row says `.guest = true`, and a link doesn't see a row it
can't change, so the share link's page is short: Enabled, Label and
Alignment, the three that change the device page's heading, plus Beep and the
Readonly tab. Change the label from the share link, then reload the owner's
page: the heading is the guest's now. (`guest` in `bitbang_settings.h` has
the details.)

The page (`main/web/index.html`) has the settings panel as a foldable left
column, mounted by one attribute, as in `camera`:

    <div data-bitbang-page=settings data-bitbang-collapsible></div>
    ...
    <script src=/__bitbang__/bitbang.js></script>

The right side shows a few of the settings -- Label as the heading, aligned by
Alignment, and dimmed when Enabled is off -- and follows as you change them.
It does not poll: it re-reads `/state` just after the panel is touched, since
each request logs a few lines on the serial console.

Keep the console open too. Every setter and action logs what it was given and
what it did, so each change shows up as the callback it ran. Restore defaults
on the Basics tab, for example, is each of that tab's setters in turn:

    I (166604) settings_tour: enabled_set(true)
    I (166604) settings_tour: quality_set(12)
    I (166605) settings_tour: interval_set(1000): stored 1000
    I (166606) settings_tour: budget_set(1048576)
    I (166606) settings_tour: label_set("tour")

Getters and `refine` hooks are not logged: they run on every read of the
settings, which happens all the time.

## The shape of a setting

Storage, a getter, a setter, and one entry in the table:

    static long s_quality = 12;

    static long quality_get(void) { return s_quality; }

    static esp_err_t quality_set(long v, char *err, size_t errlen)
    {
        s_quality = v;
        return ESP_OK;
    }

    static const bitbang_setting_t TABLE[] = {
        {
            .key = "quality", .type = BITBANG_SETTING_INT, .group = "Basics",
            .name = "Quality", .render = "slider",
            .min = 1, .max = 63, .step = 1, .defval = "12",
            .get_int = quality_get, .set_int = quality_set,
        },
    };

    bitbang_settings_register(TABLE, 1, BITBANG_SETTINGS_INIT_DEFAULTS);

`group` is the tab. `defval` is what Restore defaults goes back to, and with
`INIT_DEFAULTS` it is also what the device starts with until something is
saved. `key` is what is saved, so renaming one loses its saved value.

A setter refuses by writing a reason into `err` and returning an error. The
page shows that reason as is, so make it say what to do instead: "no spaces --
try a dash" rather than "invalid".

## The tabs

**Basics** -- the value types.

- `enabled`: a bool.
- `quality`: an int with a range, rendered as a slider. Values outside the
  range are refused before the setter runs.
- `interval`: an int with a `step`. The setter rounds, and the page shows what
  came back, so 1150 lands on 1100.
- `budget`: an int with no range at all, so a plain number field.
- `label`: a string with `maxlen` and the setter's own rules.

The last four sit under two `section` headings, Picture and Limits.

**Conditional** -- one setting turning others off. A `refine` hook adjusts a
setting's declaration at the moment the page asks for it. Here it disables
Gain while automatic gain is on, and Gain ceiling while it is off, each with a
reason shown beside it. A disabled row is advice, not a lock: a write to it is
still stored, so the manual gain is ready when automatic gain goes off.

`auto_gain`'s setter calls `bitbang_settings_invalidate`, which tells the page
to re-read the other rows.

**Choices** -- enums.

- `mode`: an enum shown as a list. Eco also lowers Quality's maximum to 20,
  through Quality's `refine` hook, and brings its value down if it was higher.
- `alignment`: the same type with `render = "radio"`.
- `preset`: a setter that writes three other settings, on two tabs. It writes
  them with `bitbang_settings_set`, so they are checked and saved as if typed
  on the page, then calls invalidate.

**Guarded** -- flags that change what the page will do.

- `api_token`: `secret`. The page masks the value, and export leaves it out.
- `usb_console`: `reboot`. The page says the change waits for a restart, which
  the Device tab's Restart gives it.
- `beep`: an action, a button that calls `run()`. It logs `beep` on the serial
  console.
- `calibrate`: an action that always fails, to show where its message goes.
- `wipe`: an action with `confirm`, asked before it runs. It only logs.

**Readonly** -- values that report rather than configure.

- `built`: has `ro_reason`.
- `psram`: a readonly bool, shown as text.
- `uptime`: `live`, so the page re-reads it while you watch.

None has a default, so this tab has no Restore defaults button.

bitBang's own settings (address, Wi-Fi, memory, log level) are on a Device
tab ahead of these.

## Reading a setting from elsewhere

`landing_server.c` never sees the table's variables. Its `/state` handler
reads values by key:

    cJSON *v = bitbang_settings_get("label");
    ...
    cJSON_Delete(v);

`bitbang_settings_set` is the write side, and goes through the same checks as
the page.

## What is not here

Nothing reaches hardware: every value is a plain variable. For a setting that
drives a pin, see `examples/hello`, whose LED switch sets a GPIO.
