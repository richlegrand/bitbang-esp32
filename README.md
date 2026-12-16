# bitBang for the ESP32

[![Build](https://github.com/richlegrand/bitbang-esp32/actions/workflows/build.yml/badge.svg)](https://github.com/richlegrand/bitbang-esp32/actions/workflows/build.yml)
[![Component Registry](https://components.espressif.com/components/richlegrand/bitbang/badge.svg)](https://components.espressif.com/components/richlegrand/bitbang)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)

![bitBang on an ESP32](docs/media/bitbang_esp32.webp)

This is part of the [bitBang](https://github.com/richlegrand/bitbang) project.

> **Not released yet.** This code is pre-release: it works, but its APIs
> and settings may still change before the first release.

Give your ESP32 a URL and open it from any browser, anywhere. No port
forwarding, no cloud account, no app to install.

[**Give it a try**](https://bitba.ng/setup/) with the web installer (literally takes 2 minutes).

## What bitBang includes 

- **Access your device with a browser from anywhere** That's the main thing
  [bitBang](https://github.com/richlegrand/bitbang) does.
- **A console in the browser** Usually, when your ESP32 program prints
  something (for status or debugging), it goes out the serial or USB port,
  and you can read it only if you're in the same room. Now you can see the
  console in your browser from anywhere. [console.md](docs/console.md)
- **Live video and audio** bitBang uses WebRTC, so media is a first-class citizen, 
  and sending and rendering live video and audio in a browser is simplified. 
  [streams.md](docs/streams.md)
- **A settings module** ESP32 applications typically have settings -- volume, white
  balance, resolution, LED brightness and so on. The settings module takes care of
  rendering to a browser and keeping the settings values across power cycles 
  (if you want). You just specify an array of structs, one entry per setting. 
  [settings.md](docs/settings.md)
- **Wi-Fi features** Losing its Wi-Fi connection can make your device
  temporarily useless (e.g. it can't reach its network from your garage, or it's
  somewhere new). As a fail-safe, it creates an access point with a captive
  portal, so you can give it the new network credentials from your phone (browser).
  [Wi-Fi](docs/api.md#wi-fi)
- **Crash reports** If your device crashes for some reason (and restarts as it should),
  you want to know that it crashed, and why. 
  A crash report is 
  generated and saved in flash upon the next boot, so it survives subsequent power cycles 
  and reboots. You can retrieve the report later from a browser.
  It includes your device's final messages and backtrace so you can diagnose and fix the 
  issue. [console.md](docs/console.md#the-crash-after-a-reset)
- **Firmware updates from the browser** You can update your device's 
  firmware from a browser anywhere with the same URL. [ota.md](docs/ota.md)

Features/options you don't need can be skipped to save resources. 
How much flash, RAM and CPU all of this takes is in
[bitbang_resources.md](docs/bitbang_resources.md). Every option you can set is
in [configuration.md](docs/configuration.md). 

## Compiling examples

You'll need
[ESP-IDF v5.5](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/get-started/)
or later, and an ESP32-S3 or ESP32 board with PSRAM, plugged in over USB.

    git clone --recursive https://github.com/richlegrand/bitbang-esp32.git
    cd bitbang-esp32/examples/hello
    . <your esp-idf>/export.sh
    idf.py build flash monitor

The commands above build for the ESP32-S3 with PSRAM. For the original ESP32, make the last
line

    idf.py -B build-esp32 -D SDKCONFIG=$PWD/sdkconfig.board-esp32 -D IDF_TARGET=esp32 build flash monitor

The first time it boots, the board has no Wi-Fi network to join, so it opens
an access point named `bitbang-` plus four characters. Join it from your
phone and choose your network. It will write the Wi-Fi 
credentials to flash and use them for subsequent boot cycles. To get the device's URL you
will need to use the ESP-IDF tool `idf.py monitor` or go to [https://espressif.github.io/esptool-js/](https://espressif.github.io/esptool-js/), connect with your device, and click on reset. The monitor will print
two URLs in a box, along with a QR code:
```
+-------------------------------------------------------------------------------------------------+
|  Owner link (yours, can change anything):  https://bitba.ng/UhX1tQn1RlojoQe1uZ2k7w#wxPjTxj6CYI  |
|  Share link (no admin, hand this out):     https://bitba.ng/UhX1tQn1RlojoQe1uZ2k7w#4p9JaPQa23Y  |
+-------------------------------------------------------------------------------------------------+
Owner link, to scan:
█████████████████████████████████
██ ▄▄▄▄▄ █▀  ▀▀ ▄ ▀▀████ ▄▄▄▄▄ ██
██ █   █ █▄▀█▄ █▄  ▄▀▀ █ █   █ ██
██ █▄▄▄█ █ ▄▀█▀▄█ █  ▀██ █▄▄▄█ ██
██▄▄▄▄▄▄▄█ █ █▄█ █ ▀▄█▄█▄▄▄▄▄▄▄██
██▄▄▀▄▀█▄▄▀▀█     ▀▀ █▄▀ ▄▄▀▄▄▀██
██  ▀▄█▄▄ ▀▀▀▀ ▀█▀ █   ████▄  ███
██▄ ▄▀▄▀▄ ▀▀▄██▄▄██▀▀▄▀▀▄██▄█▄▄██
██▄▀▀▀▄█▄█▄█▀▄▄ ▀▀█▀▄▀█ ▀▄▄ ▄ ▄██
███▀█▄▀█▄ ▀ ▄  ▀██▄ ██▄ ▀ █▀█▄▀██
██▄█▄█ █▄▀▄▄█▀▄▄▀▀█▀██▀ █  ██  ██
██▄█▄█▄█▄▄ ▀▄█▀▄ █ ███ ▄▄▄ █ ▀▀██
██ ▄▄▄▄▄ █▄█▀█   ▀▄▄▀▄ █▄█ ▀▀▄▀██
██ █   █ █▀▄ ▀▀█▀▀█▄█▀ ▄   ▀▀█▄██
██ █▄▄▄█ █▀▀ ▄▄▀██▀▀▄  ██▀ ▄▄▀▄██
██▄▄▄▄▄▄▄█▄██▄▄██▄█▄█▄▄▄▄█▄▄█▄███
▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀

```
Open the owner URL, or scan the QR code with your phone. The URLs are stored in flash and stay the same as long as the flash isn't erased. 

The owner link includes privileged things like a restart button, console, device settings, and OTA firmware update. You can hand the share link to a friend and expect that they won't break anything. 

## Examples

| Example | What it does |
|---|---|
| [hello](examples/hello) | The simplest (minimal) example |
| [camera](examples/camera) | Stream live video and audio to your browser |
| [settings_tour](examples/settings_tour) | Shows the different settings and modes the settings module offers |
| [waveforms](examples/waveforms) | Lets you manipulate all the available GPIOs remotely, with a "scope" to watch them |
| [file_server](examples/file_server) | ESP-IDF's own `file_serving` example, but bitBang-ified |
| [repl](examples/repl) | An `esp_console` command line (like a shell) you can reach from a browser |

## Add bitBang to your project

BitBang is an ESP-IDF component on the
[component registry](https://components.espressif.com/components/richlegrand/bitbang).
You'll need ESP-IDF v5.5 or later and an ESP32 or ESP32-S3 with PSRAM. In short:

1. Add it: `idf.py add-dependency "richlegrand/bitbang"`.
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
- [The road to the stack](road-to-the-stack.md): how `bitbang-esp32` came to run on Amazon's KVS WebRTC SDK, and why it's open.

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
