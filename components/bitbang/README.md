# bitBang for ESP-IDF

Reach an ESP32 from any browser, anywhere, by a URL. The device registers
with the bitBang signaling server and talks to the browser over WebRTC data
channels, so it needs no port forwarding, no cloud account and no app.

What a device gets:

- **Its own web pages**, served by an ordinary `esp_http_server` in your
  firmware, as if the browser were on the same network.
- **A settings page**: declare a table of values in C and the browser renders
  them, with persistence in NVS.
- **A console**: the device's log in the browser, with input.
- **Crash reports**: the last messages and backtrace of a crash, kept across a
  power cycle and shown on the next boot.
- **Wi-Fi that recovers**: with no network to join, the device opens an access
  point and a captive portal to be given one.
- **Firmware updates** from the browser, with rollback (optional).
- **Live media streams**, such as a camera's video (optional).

This component pulls in the rest: `bitbang_signaling`, `bitbang_httpd`,
`bitbang_settings`, `bitbang_console`, `bitbang_ota`, `bitbang_stream`, and
our build of the KVS WebRTC SDK's ESP-IDF port.

## Requirements

- ESP-IDF v5.5 or later.
- An ESP32 or ESP32-S3 **with PSRAM**: an ESP32 WROVER module or the
  ESP32-CAM; an ESP32-S3 with octal PSRAM (N8R8 modules, the ESP32-S3-EYE,
  the XIAO ESP32S3 Sense). Boards without PSRAM can't run it.
- 4 MB of flash or more. A bitBang image is 1.7 to 1.9 MB, larger than
  ESP-IDF's default partition tables allow.

## Adding it to a project

1. **Add the component,** and let ESP-IDF download it. A new project targets
   the original ESP32; for an S3, run `idf.py set-target esp32s3` first.

       idf.py add-dependency "richlegrand/bitbang"
       idf.py reconfigure

2. **Copy its settings and a partition table** next to your top-level
   `CMakeLists.txt`:

       cp managed_components/richlegrand__bitbang/sdkconfig.bitbang* .
       cp managed_components/richlegrand__bitbang/partitions/ota_4mb.csv partitions.csv

   `sdkconfig.bitbang` has the settings bitBang can't work without, and the
   tuning it was measured with; `sdkconfig.bitbang.esp32s3` is read by itself
   on an S3. The partition table has two app slots, so the device can be
   updated from the browser, and a core dump partition for crash reports. On
   8 MB of flash, take `ota_8mb.csv` instead.

3. **List the settings first** in your top-level `CMakeLists.txt`, before
   `project.cmake`, so your own file overrides them:

   ```cmake
   set(SDKCONFIG_DEFAULTS "sdkconfig.bitbang" "sdkconfig.defaults")
   include($ENV{IDF_PATH}/tools/cmake/project.cmake)
   ```

4. **Describe your board** in `sdkconfig.defaults`:

   ```
   CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y
   CONFIG_PARTITION_TABLE_CUSTOM=y
   CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"
   ```

   With 8 MB, `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y` instead. An ESP32-S3 with
   octal PSRAM also needs `CONFIG_SPIRAM_MODE_OCT=y`.

5. **Require the component** in your main component's `CMakeLists.txt`:

   ```cmake
   idf_component_register(
       SRCS "main.c"
       INCLUDE_DIRS "."
       REQUIRES bitbang esp_http_server
   )
   ```

6. **Delete any generated `sdkconfig`,** so the defaults are read, and build.

A build missing a setting bitBang can't work without stops with an `#error`
naming it.
[configuration.md](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/configuration.md)
lists every option and what `sdkconfig.bitbang` sets and why.

## A first device

The smallest useful one: a page of its own at the device's URL.

```c
#include "esp_http_server.h"
#include "bitbang.h"

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, "<h1>Hello from an ESP32</h1>"
                                   "<p><a href=\"/*settings\">Settings</a>");
}

void app_main(void)
{
    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(bitbang_init(&cfg));        /* NVS, identity, Wi-Fi */

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &hcfg));
    httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));

    ESP_ERROR_CHECK(bitbang_start(server));     /* connect and serve */
}
```

Requests from the browser go straight into your server's handlers, with no
socket in between. Between `bitbang_init` and `bitbang_start` is where a
program registers its settings tables and streams.

## Wi-Fi

The first time, the device has no network to join, so it opens an access
point named `bitbang-` and four characters of its ID. Join it from a phone
and a page asks for your network. The network that connects is stored.

For a build that connects without that step, set the default network in
menuconfig (bitBang > Wi-Fi), or in a `sdkconfig.defaults` you keep out of
version control:

```
CONFIG_BITBANG_WIFI_SSID="your network"
CONFIG_BITBANG_WIFI_PASSWORD="its password"
```

## The links

Once connected, the device prints two links to the console in a box, and after
each boot a QR code of the owner link, for a phone to scan. The **owner link**
can do anything, settings and firmware updates included, so keep it to
yourself. The **share link** uses the device and changes only the settings you
mark for guests; it's the one to hand out. Anyone who has a link can open the
device, so treat both like passwords. For a second factor, set a PIN (bitBang >
PIN in menuconfig).
[The device's links](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/api.md#the-devices-links)
has the details.

The device's identity, an RSA key generated on first boot, lives in NVS.
Erasing NVS gives the device new links.

## Updates from the browser

Off by default. With the partition table above, add:

```
CONFIG_BITBANG_OTA=y
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
```

A new image boots on probation, and deciding when to accept it is the app's
job: mark it valid too early and a broken image is a device someone has to
re-flash over USB.
[Probation and acceptance](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/ota.md#probation-and-acceptance)
has the approach the camera example takes: accept on the first registration,
and restart into the previous image if that hasn't happened in 10 minutes.

## Documentation

The guides ship in this component's `docs/` folder, and are on
[GitHub](https://github.com/richlegrand/bitbang-esp32/tree/main/docs):

- `api.md`: `bitbang_init` and `bitbang_start`, the config struct, serving
  pages, Wi-Fi and provisioning, the device's links and PIN
- `configuration.md`: every menuconfig option, and what `sdkconfig.bitbang`
  sets and why
- `settings.md`: settings tables, persistence, the settings page
- `console.md`: the device console, crash reports and the console page
- `ota.md`: firmware updates, partitions, rollback and probation
- `streams.md`: media streams, with a camera as the worked example
- `bitbang_resources.md`: how much flash, internal RAM, PSRAM and CPU
  bitBang adds, with no clients and per client, and whether it's worth it

## License

MIT, for the bitBang components. The KVS WebRTC port's components are
Apache-2.0 (Amazon and Espressif), except `esp_usrsctp` (BSD-3-Clause),
`libsrtp2` (Apache-2.0 and BSD-3-Clause) and `libwebsockets` (MIT); each
carries its own license file.
