# camera

![The camera example](../../docs/media/camera.webp)

A camera you can watch from anywhere. One page has the live video, the
sensor's controls beside it and the device's log underneath, and the firmware
can be updated from the browser.

Tested on the ESP32-S3-EYE, whose settings are the defaults here.

## Build and flash

    idf.py build flash monitor

The camera driver comes from the ESP Component Registry, pinned to 2.1.8 in
`main/idf_component.yml`, and is fetched on the first build. To build against
a checkout of the driver instead, point `ESP32_CAMERA` at it:

    ESP32_CAMERA=~/src/esp32-camera idf.py build

For Wi-Fi, either put your network in `sdkconfig.defaults.local`:

    cp sdkconfig.defaults.local.example sdkconfig.defaults.local
    $EDITOR sdkconfig.defaults.local

or leave it out. With no network to join, the device opens an access point
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

### Boards

An image is built for one board, named with `-D BITBANG_BOARD=<id>`. Without
one, it's the ESP32-S3-EYE. The ids are the web installer's:

| `BITBANG_BOARD` | Board | Camera | Microphone | Screen | Tested |
|---|---|---|---|---|---|
| `esp32s3-eye` | Espressif ESP32-S3-EYE | yes | I2S | 240x240 | yes |
| `xiao-esp32s3-sense` | Seeed Studio XIAO ESP32S3 Sense | yes | PDM | | yes |
| `esp32s3-cam` | Freenove-style ESP32-S3-CAM | yes | | | camera |
| `esp32-cam-ai-thinker` | AI-Thinker ESP32-CAM | yes | | | yes |
| `esp32-wrover-kit` | ESP-WROVER-KIT | yes | | | no |
| `custom` | yours, pins in menuconfig | | | | |

The board's file in `boards/` sets its chip, so there's no `IDF_TARGET` to
pass (except for `custom`, which has no chip of its own). The image is named
`camera-<id>`, which is how the update page tells a camera for one board from
a camera for another. Give each board its own build folder and sdkconfig, so
two boards' builds don't overwrite each other:

    idf.py -B build-xiao -D SDKCONFIG=$PWD/sdkconfig.xiao \
           -D BITBANG_BOARD=xiao-esp32s3-sense flash monitor

The build refuses a folder set up for a different board, and a board changed
in menuconfig rather than with `BITBANG_BOARD`.

The settings come in layers, each overriding the last: `sdkconfig.defaults`
for every board, `sdkconfig.defaults.<chip>` for the chip's usual module
(flash, PSRAM, console, partition table), then the board's file.

The ESP32-CAM works with one viewer at about 250 KB/s, against the S3's 290.
Its file has what was measured.

`BITBANG_OVERLAYS` adds files from `overlays/` on top, comma-separated, in
order. If an ESP32's boot log says `chip revision: v3.x`, `esp32-rev3` gives
about 16 KB more internal RAM; the image then refuses to boot on an older
chip:

    idf.py -B build-ai-thinker -D SDKCONFIG=$PWD/sdkconfig.ai-thinker \
           -D BITBANG_BOARD=esp32-cam-ai-thinker -D BITBANG_OVERLAYS=esp32-rev3 \
           flash monitor

## Opening it

The monitor prints the device's two links in a box once it registers,

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

followed, the first time after each boot, by the owner link as a QR code to
scan with a phone (drawn for a dark terminal; turn it off with "Print a QR
code of the owner link" under bitBang in menuconfig).

The code after `#` is what grants access. The owner link can change anything,
firmware updates included, so keep it to yourself. The share link watches the
camera but can't change or maintain it, so it's the one to hand out, to people
who should see the camera.

The page (`main/web/index.html`) is a few tags and no rendering code of its
own:

    <div data-bitbang-page=settings data-bitbang-collapsible></div>
    <canvas data-bitbang-stream=cam></canvas>
    <audio data-bitbang-stream=cam controls></audio>
    <div data-bitbang-page=console data-bitbang-collapsible></div>
    <script src=/__bitbang__/bitbang.js></script>

`bitbang.js` fills them in: the settings column, video drawn on the canvas,
audio if the device sends it, and the console. Both panels fold. Video goes
over a data channel of its own as whole JPEG frames, which every browser can
draw, including on iOS.

Opened directly on the LAN, at the device's IP address, the page falls back to
the `/stream` endpoint in an image instead.

## How fast

With one viewer, about 285 to 300 KB/s of video on the S3-EYE. The frame
rate that buys depends on Frame size, Quality and the scene; the page shows it
under the video.

**Each viewer gets their own copy,** so two viewers each get about half.
Two tabs open on the same camera count as two viewers: if the frame rate
drops by half, check for a second tab first.

## The settings

The Camera tab is the sensor: frame size and quality, image adjustments,
exposure and gain, white balance and the sensor's corrections. It is declared
in `main/camera_settings.c` with `bitbang_settings`, so the page draws it and
checks values against it, and every value is saved. A manual control greys out
while its automatic counterpart is on, with the reason beside it.

## The microphone

On in this example's `sdkconfig.defaults` ("Capture the microphone and send it
as cam/audio" under bitBang camera in menuconfig). Audio is u-law over its own
data channel, and once a second the log shows its level, which tells a dead
microphone from a transport problem. Each board in `main/board.c` says which
microphone it has: the S3-EYE's I2S one, the XIAO's PDM one, or none. The XIAO's samples go through a DC-blocking filter first,
since this chip's PDM receiver has no high-pass of its own.

## Updating the firmware

This example has two app slots (`partitions/ota_8mb.csv` at the repo root) and
`CONFIG_BITBANG_OTA=y`. Open `/*ota` on the device, after the access code in
the URL, and upload `build/camera.bin`. The device restarts into it.

A new image boots on probation. It is accepted once it registers with the
server; if it has not within ten minutes, the device restarts and the
bootloader goes back to the previous image. So an update that cannot get
online undoes itself.

Expect the upload to be slow while video is playing: the two share one
connection.

## Menuconfig

Under **bitBang camera**: the board, its pins and the microphone.

Under **bitBang**: the library's settings, the same in every example. Wi-Fi
(the default network, and an access point test that forgets the stored
network at every boot, for trying Wi-Fi setup), the signaling server, the
console, updates, and diagnostics (the KVS SDK's own debug log, and sending
requests over a loopback socket instead of straight into the server).

## What is in it

- `main/camera_main.c`: startup, the update probation, and a memory
  report every ten seconds.
- `main/camera_server.c`: an ordinary `esp_http_server` camera server -- the
  page, `/capture`, `/stream`, `/stats` -- plus the `cam` stream.
- `main/camera_settings.c`: the sensor's controls as a settings table.
- `main/audio_stream.c`: the microphone.
- `main/flash.c`: the flash LED, on a board with one.
- `main/display.c`: the screen, on a board with one: a QR code for the share
  link, or for the setup access point while it provisions. Turn it off
  (bitBang camera, Show the share link on the board's screen) to have the
  screen to yourself.
- `main/board.c`: the board this image is for, one of the table above.
