# bitBang for the ESP32

[![Build](https://github.com/richlegrand/bitbang-esp32/actions/workflows/build.yml/badge.svg)](https://github.com/richlegrand/bitbang-esp32/actions/workflows/build.yml)
[![Component Registry](https://components.espressif.com/components/richlegrand/bitbang/badge.svg)](https://components.espressif.com/components/richlegrand/bitbang)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)

This is part of the [bitBang](https://github.com/richlegrand/bitbang) project.

> **Not released yet.** This code is pre-release: it works, but its APIs
> and settings may still change before the first release.

Give your ESP32 a URL and open it from any browser, anywhere. No port
forwarding, no cloud account, no app to install. Under the hood it's WebRTC,
by way of our fork of Espressif's port of the AWS KVS WebRTC SDK
([how we got here](https://github.com/richlegrand/bitbang/blob/main/road-to-the-stack.md)).

**Just want to try it?** The [web installer](https://bitba.ng/setup/) puts a
ready-made example on your board from Chrome or Edge, with nothing to install.

## What you get

- **Your web pages, from anywhere.** Register handlers on `esp_http_server`
  as you always have, and hand the server to bitBang. Your pages come over
  the link, encrypted end to end. [Serving pages](docs/api.md#serving-pages)
- **Two links.** The owner link can do anything; the share link uses the
  device and changes only the settings you mark for guests, so it's the one
  to hand out. A PIN can be
  added as a second factor. [The device's links](docs/api.md#the-devices-links)
- **A settings page,** without writing any HTML. Declare a table of settings,
  each with a getter and a setter, and bitBang draws the page, checks every
  value and saves it across reboots. A built-in Device tab shows the network,
  signal, memory and uptime, and has a restart button.
  [settings.md](docs/settings.md)
- **A console in the browser.** The device's log, including what was logged
  before you connected, and the last words of a boot that crashed. It can
  take typed input too, which makes it a serial terminal you can reach from
  anywhere. [console.md](docs/console.md)
- **Firmware updates from the browser,** over the same link, with rollback if
  the new image doesn't come up. Off until you turn it on.
  [ota.md](docs/ota.md)
- **Live video and audio.** Send a camera feed or a microphone to every
  browser that's watching. The camera example does both.
  [streams.md](docs/streams.md)
- **Wi-Fi that looks after itself.** A new board opens an access point with
  a captive portal, so you can give it a network from your phone. A network
  is kept only once it works, and if it goes away the portal opens again.
  Bring your own `netif` and bitBang leaves the network alone.
  [Wi-Fi](docs/api.md#wi-fi)

How much flash, RAM and CPU all of this takes is in
[bitbang_resources.md](docs/bitbang_resources.md). Every option you can set is
in [configuration.md](docs/configuration.md).

## Quick start

Build an example and put it on your board. You need
[ESP-IDF v5.5](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/get-started/)
or later, and an ESP32-S3 or ESP32 board with PSRAM, plugged in over USB.

    git clone --recursive https://github.com/richlegrand/bitbang-esp32.git
    cd bitbang-esp32/examples/hello
    . <your esp-idf>/export.sh
    idf.py build flash monitor

That builds for the ESP32-S3 (with octal PSRAM, the usual kind). For the
original ESP32, make the last line

    idf.py -B build-esp32 -D SDKCONFIG=$PWD/sdkconfig.board-esp32 -D IDF_TARGET=esp32 build flash monitor

The first time it boots, the board has no Wi-Fi network to join, so it opens
an access point named `bitbang-` plus four characters. Join it from your
phone, pick your network, and the board remembers it. Then the monitor prints
two links in a box, along with a QR code:

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

Open the owner link in any browser, anywhere. (Ta-da!)

## Examples

Each builds the same way from its own directory, and each has a README.

| Example | What it does |
|---|---|
| [hello](examples/hello) | The smallest bitBang device worth having: a page, an LED you can switch from anywhere, the free memory |
| [camera](examples/camera) | A camera you can watch from anywhere: live video and audio, the sensor's controls, the device's log, firmware updates |
| [settings_tour](examples/settings_tour) | Every kind of setting, each with a note saying how it was declared |
| [waveforms](examples/waveforms) | The board's pins from anywhere, and a logic scope to watch them |
| [file_server](examples/file_server) | ESP-IDF's own `file_serving` example, reachable from anywhere |
| [repl](examples/repl) | An `esp_console` command line in a browser |

## Add bitBang to your project

bitBang is an ESP-IDF component on the
[component registry](https://components.espressif.com/components/richlegrand/bitbang).
You need ESP-IDF v5.5 or later, 4 MB of flash, and an ESP32 or ESP32-S3
**with PSRAM**. In short:

1. Add it: `idf.py add-dependency "richlegrand/bitbang^0.1.3"`.
2. Copy in its settings (`sdkconfig.bitbang*`) and a partition table.
3. List `sdkconfig.bitbang` first in `SDKCONFIG_DEFAULTS`.
4. Describe your board in `sdkconfig.defaults`: flash size, partition table,
   PSRAM mode.
5. Call two functions:

   ```c
   bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
   ESP_ERROR_CHECK(bitbang_init(&cfg));          /* NVS, identity, Wi-Fi */

   /* start esp_http_server and register your pages, as always */

   ESP_ERROR_CHECK(bitbang_start(server));       /* connect and serve */
   ```

6. Delete the old `sdkconfig`, build and flash.

The [component's README](components/bitbang/README.md) walks through each step
with the exact files and commands, and [api.md](docs/api.md) covers the rest of
the API.

## Documentation

- [api.md](docs/api.md): `bitbang_init` and `bitbang_start`, the config
  struct, serving pages, Wi-Fi and provisioning, the device's links
- [configuration.md](docs/configuration.md): every menuconfig option, and
  what `sdkconfig.bitbang` sets and why
- [settings.md](docs/settings.md): the settings table, persistence, the
  settings page and its HTTP interface
- [console.md](docs/console.md): the device console, its backlog, crash
  excerpts, input, and the console page
- [ota.md](docs/ota.md): firmware updates, partitions, rollback and probation
- [streams.md](docs/streams.md): live media, on the device and in the page,
  with the camera's video and audio as the worked example
- [bitbang_resources.md](docs/bitbang_resources.md): how much flash, RAM and
  CPU bitBang takes, and how to get some back

## Contributing

Building from a clone, working on our KVS fork, and how the pieces fit are in
[CONTRIBUTING.md](CONTRIBUTING.md). Questions go in
[Discussions](https://github.com/richlegrand/bitbang/discussions), and bugs in
[issues](https://github.com/richlegrand/bitbang-esp32/issues).

## License

MIT. Third-party libraries retain their own licenses. These include Amazon's
KVS WebRTC SDK (Apache 2.0), and usrsctp and libsrtp (both BSD 3-Clause).
[The component's README](components/bitbang/README.md#license) has the full
list.
