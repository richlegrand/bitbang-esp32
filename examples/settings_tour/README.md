# settings_tour

Every kind of setting bitBang can put on a device's settings page, each with a
note saying how it was declared. Read `main/settings_table.c` with the page
open beside it: the file goes in the same order as the tabs.

[A settings page](../../docs/settings.md) comes with every bitBang device. Your sketch declares a table
of settings, each with a getter and a setter, and bitBang renders it, checks
values against it, and saves what is written to flash. No HTML, no JSON, and
nothing to keep in step between the device and the page.

## Configure, build, flash, and run

For Wi-Fi, you can either configure your network in menuconfig 
(`idf.py menuconfig`) under `bitBang→Wi-Fi`

or leave it out. With no network to join, the device opens [an access point](../../docs/api.md#wi-fi-provisioning)
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

Set your chip (`esp32s3` or `esp32`), then build:

    idf.py set-target esp32s3
    idf.py build flash monitor

The monitor prints [the device's two links](../../docs/api.md#the-devices-links) and a QR code in a box once it registers,

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

Scan the QR code or copy the owner link and bring it up in a browser. 

Take the tour with the owner link, which sees and changes everything. Then
open the share link, for what a guest gets.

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

`group` is the tab. `defval` is what Restore defaults goes back to. `key` is
what is saved, so renaming one loses its saved value.
