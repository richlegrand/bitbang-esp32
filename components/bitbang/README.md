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

## Adding it to a project

It needs ESP-IDF v5.5 or later, an ESP32 or ESP32-S3 with PSRAM, and 4 MB of
flash.
[Adding bitBang to a project](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/api.md#adding-bitbang-to-a-project)
has the steps: the dependency, its settings and partition table, and two
calls.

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

The first time, the device has no network to join, so it opens [an access
point](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/api.md#wi-fi-provisioning) named `bitbang-` and four characters of its ID. Join it from a phone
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
device, so treat both like passwords. For a second factor, [set a PIN](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/api.md#pin) (bitBang >
PIN in menuconfig).
[The device's links](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/api.md#the-devices-links)
has the details.

The device's identity, an RSA key generated on first boot, lives in NVS.
Erasing NVS gives the device new links.

## Updates from the browser

Off by default. With the [partition table](https://github.com/richlegrand/bitbang-esp32/blob/main/docs/api.md#adding-bitbang-to-a-project), add:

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

- `api.md`: adding bitBang to a project, `bitbang_init` and `bitbang_start`,
  the config struct, serving pages, Wi-Fi and provisioning, the device's
  links and PIN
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
