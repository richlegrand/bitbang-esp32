# bitBang for the ESP32

[![Build](https://github.com/richlegrand/bitbang-esp32/actions/workflows/build.yml/badge.svg)](https://github.com/richlegrand/bitbang-esp32/actions/workflows/build.yml)
[![Component Registry](https://components.espressif.com/components/richlegrand/bitbang/badge.svg)](https://components.espressif.com/components/richlegrand/bitbang)
![License](https://img.shields.io/github/license/richlegrand/bitbang-esp32)

This is part of the [bitBang](https://github.com/richlegrand/bitbang) project.

> **Not released yet.** This code is pre-release: it works, but its APIs
> and settings may still change before the first release.

Give your ESP32 a URL and open it from any browser, anywhere. No port
forwarding, no cloud account, no app to install. Under the hood it's
WebRTC, by way of our fork of Espressif's port of the AWS KVS WebRTC SDK
([how we got here](https://github.com/richlegrand/bitbang/blob/main/road-to-the-stack.md)).

The ESP32 is a remarkable chip. For a few dollars you get two CPU cores,
Wi-Fi, megabytes of PSRAM, hardware crypto, DMA engines that move data while
the CPUs do something else, and a camera interface that can take in a video
stream. In the typical ESP32 project, most of that silicon sits idle. One core
blinks an LED, reads a sensor and serves a web page now and then, while the
rest of the chip waits. 

WebRTC is the same technology your browser uses for
video calls: encrypted, peer to peer, and low latency. Running it takes advantage of the ESP32's capabilities. Both cores share the load, the crypto hardware secures every connection, PSRAM holds the buffers that keep video smooth, and DMA brings in pictures and sound without bothering the CPUs. The result is live
video and audio (or what have you), encrypted in real time and sent over the
internet, straight to your phone, computer, etc. from a board that costs about as much as a cheeseburger.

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
phone, pick your network, and the board remembers it. Then the monitor
prints two links in a box, along with a QR code:

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

Open the owner link in any browser, anywhere. (Ta-da!) The other examples
build the same way from their own directories; [Layout](#layout) lists them,
and each has a README.

## Wi-Fi that looks after itself

BitBang handles the Wi-Fi for you, so your program doesn't have to.

- **No network yet?** The board opens an access point with a captive portal.
  Join it from your phone, pick a network, and you're done.
- **A network that works is kept.** It's stored in NVS only after it reaches
  the signaling server, so a mistyped password can't strand the board.
- **Network gone?** If it stays down for a while (five minutes by default),
  the portal opens again, even while your program keeps running. When the
  old network comes back, the access point closes by itself.
- **Moving the board?** The owner can change the network on the settings
  page's Device tab. Apply tries the new one and falls back to the old one if
  it can't get through.
- **The web installer** sets the network over USB, so a freshly flashed board
  comes up online.

Got Ethernet or your own Wi-Fi code? Pass your own `netif` and bitBang leaves
the network alone. [docs/api.md](docs/api.md#wi-fi) has the details.

## Add bitBang to your project

Six steps from an ESP-IDF project to a device you can open from anywhere.
You need ESP-IDF v5.5 or later, 4 MB of flash, and an ESP32 or ESP32-S3
**with PSRAM**.

The original ESP32 and the S3 take the same steps. An ESP32 with PSRAM, such
as a WROVER module or the ESP32-CAM, needs nothing extra: ESP-IDF's PSRAM
defaults suit it. The S3 gets one more line in step 4, and its own tuning
file comes along by itself in step 3.

1. **Add the component,** and let ESP-IDF download it. A new project
   targets the original ESP32; for an S3, run `idf.py set-target esp32s3`
   first.

       idf.py add-dependency "richlegrand/bitbang^0.1.3"
       idf.py reconfigure

2. **Borrow its settings and its partition table.** They arrive with the
   component; copy them next to your top-level `CMakeLists.txt`:

       cp managed_components/richlegrand__bitbang/sdkconfig.bitbang* .
       cp managed_components/richlegrand__bitbang/partitions/ota_4mb.csv partitions.csv

   On 8 MB of flash, take `ota_8mb.csv` instead.

3. **Name the settings** in your top-level `CMakeLists.txt`, before
   `project.cmake`. On an S3, ESP-IDF picks up `sdkconfig.bitbang.esp32s3`
   by itself; on the original ESP32 there's no such file, and none is
   needed:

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

   With 8 MB of flash, say `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y` instead (one
   size line, not both), to go with `ota_8mb.csv`. An ESP32-S3 with octal
   PSRAM (N8R8 modules, the S3-EYE, the XIAO) also needs
   `CONFIG_SPIRAM_MODE_OCT=y`. The original ESP32 needs nothing more.

5. **Call two functions.** `bitbang_init` brings up NVS, the device's
   identity and Wi-Fi; `bitbang_start` connects and serves your pages:

   ```c
   #include "esp_http_server.h"
   #include "bitbang.h"

   void app_main(void)
   {
       bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
       ESP_ERROR_CHECK(bitbang_init(&cfg));

       httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
       httpd_handle_t server = NULL;
       ESP_ERROR_CHECK(httpd_start(&server, &hcfg));
       /* register your own pages on `server` here */

       ESP_ERROR_CHECK(bitbang_start(server));
   }
   ```

   Add `bitbang esp_http_server` to `REQUIRES` in your main component's
   `CMakeLists.txt`.

6. **Delete any old `sdkconfig`,** so the new defaults are read, then build:

       rm -f sdkconfig
       idf.py build flash monitor

   The first time, the device has no network, so it opens an access point
   named `bitbang-` plus four characters. Join it from your phone, pick your
   Wi-Fi, and the device saves it in NVS, so it's a one-time thing. Then it
   prints its owner and share links in a box (and a QR code, for good
   measure). Open the owner link from anywhere. (Ta-da!)

The component's [README](components/bitbang/README.md) has the details
behind each step, and [docs/api.md](docs/api.md) has everything else.

## Layout

    components/                     the library: bitbang (start here),
                                    bitbang_signaling, bitbang_stream,
                                    bitbang_settings, bitbang_console,
                                    bitbang_httpd, bitbang_ota
    docs/                           developer guides, below
    examples/hello/                 one page, an LED switch, free memory
    examples/settings_tour/         every kind of setting, each explained
    examples/camera/                live video, sensor settings, updates
    examples/waveforms/             the board's pins and a logic scope
    examples/file_server/           ESP-IDF's file_serving example, from anywhere
    examples/repl/                  an esp_console command line in a browser
    tools/bitbang_bench/            transport benchmark
    third_party/kvs-webrtc-esp/     our KVS WebRTC fork, a submodule
    bitbang.cmake                   include from a project to use all of it

## Documentation

Guides for writing firmware with the library, and the pages it serves:

- [docs/api.md](docs/api.md): adding bitBang to a project, `bitbang_init` and
  `bitbang_start`, the config struct, serving pages, Wi-Fi and provisioning,
  the device URL and QR code, menuconfig
- [docs/streams.md](docs/streams.md): media streams, on the device and in the
  page, with the camera's video and audio as the worked example
- [docs/settings.md](docs/settings.md): settings tables, persistence, the
  settings page and its HTTP interface
- [docs/bitbang_resources.md](docs/bitbang_resources.md): how much flash,
  internal RAM, PSRAM and CPU bitBang adds, with no clients and per client,
  and whether it's worth it
- [docs/console.md](docs/console.md): the device console, its backlog, input,
  and the console page
- [docs/ota.md](docs/ota.md): firmware updates, partitions, rollback and
  probation

## Building

Needs ESP-IDF v5.5.x. Our fork of the KVS WebRTC SDK comes with this repo as
a submodule, `third_party/kvs-webrtc-esp`:

    git clone --recursive https://github.com/richlegrand/bitbang-esp32.git

In a clone made without `--recursive`, run
`git submodule update --init --recursive`.

For your own project, include `bitbang.cmake` from its top-level
`CMakeLists.txt`, before `project.cmake`; it adds our components and the
fork's. Then list `sdkconfig.bitbang`, the settings bitBang needs plus its
measured tuning, ahead of your own defaults so yours win:

    include(path/to/bitbang-esp32/bitbang.cmake)
    set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
    include($ENV{IDF_PATH}/tools/cmake/project.cmake)

The board is yours to set: target, flash size, PSRAM mode, console port and
partition table. A build missing a setting bitBang cannot run without stops
with an `#error` naming it. Updates over bitBang are off unless
`CONFIG_BITBANG_OTA=y`, which needs a table with two app slots
(`partitions/ota_8mb.csv` or `ota_4mb.csv`) and bootloader rollback. Its
cost is the second slot's flash; the RAM it uses is negligible.

Set `KVS_ESP_PORT` to another checkout's `esp_port` directory to build
against that instead, for example while working on the fork.

    . <your esp-idf>/export.sh
    cd examples/hello
    cp sdkconfig.defaults.local.example sdkconfig.defaults.local   # then fill in wifi
    idf.py build flash monitor

### KVS settings

The KVS port has two menus in menuconfig, and three of their settings matter
to bitBang:

- **Maximum concurrent streams** (App WebRTC Configuration): sessions at
  once. It is one more than the clients served, since a reconnecting browser
  needs a slot before the session it replaces is reclaimed.
  `sdkconfig.bitbang` sets 4, three clients; the camera example sets 3. Each
  session costs pthreads with 32-48 KB stacks.
- **Enable Data channel support** (KVS WebRTC Configuration): must stay on.
  Everything bitBang serves goes over data channels, and a build with it off
  stops with an `#error`.
- **Log transport timing and state** (KVS WebRTC Configuration): reports from
  the DTLS, ICE and SCTP layers every five seconds, for transport problems.
  Off by default; it buries everything else in the log.

### The fork

`beta-reference-esp-port` needs changes to serve a data channel to a browser
(three at first, about 60 commits now: DTLS, SCTP, teardown,
instrumentation); they live on the `bitbang` branch of the fork rather than as
a patch file here.

This repo pins one commit of that branch. After pushing new work to the
fork, move the pin forward and commit it here:

    cd third_party/kvs-webrtc-esp
    git pull origin bitbang
    git submodule update --init --recursive
    cd ../..
    git add third_party/kvs-webrtc-esp

The submodule is shallow (`shallow = true` in `.gitmodules`): the fork's
full history is about 900 MB, the pinned commit about 8 MB.

To pull upstream in, in a full checkout of the fork:

    git fetch upstream
    git merge upstream/beta-reference-esp-port
    git push origin bitbang

Merge rather than rebase: releases pin commits of this branch, so its
history is never rewritten. To offer a change upstream, cherry-pick it onto
a fresh branch from `upstream/beta-reference-esp-port` and open the pull
request from that. Each bitBang release tags the fork (`bitbang-r1`, ...).
`upstream` has its push URL disabled on purpose.

## Knowing what is on the chip

The boot banner's "Compile time" is stale: IDF only regenerates the app
descriptor when its own source changes, so it can name an older build than
the one running. The example logs its ELF hash instead:

    I (815) hello: bitBang hello, build 577736eb783e3452

`idf.py build` prints the same value, so a flash that did not take is one
line to spot rather than an hour.

## Status

Registration, verify, and the data channel work. A device generates its
RSA-2048 key on first boot and keeps it in NVS; the UID and public key are
derived from it at load. On the ESP32-S3-EYE, `examples/hello` leaves about
89 KB of internal RAM free at the low-water mark with a session open.

Each offer carries a fresh challenge, and verify accepts a payload only if it
names that challenge and the answer SDP's DTLS fingerprint
(`components/bitbang_signaling/src/verify_binding.c`, tested on the host in
`components/bitbang_signaling/host_test`). The older payload, from connectors
that predate the challenge (bitbang CLI 0.5.3 and earlier), is refused, since
whoever captured one could send it again.

## License

MIT. Third-party libraries retain their own licenses. These include Amazon's
KVS WebRTC SDK (Apache 2.0), and usrsctp and libsrtp (both BSD 3-Clause).
[The component's README](components/bitbang/README.md#license) has the full
list.
