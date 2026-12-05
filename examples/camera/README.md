# camera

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

### Another board

Choose it under bitBang camera, Camera board, in menuconfig: ESP32-S3-EYE
(also Freenove-style ESP32-S3-CAM), ESP32-CAM classic (aka AI-Thinker), Seeed
XIAO ESP32S3 Sense, ESP-WROVER-KIT, or Custom with your own pins.
`sdkconfig.defaults` also names the S3-EYE's chip, flash size, PSRAM mode and
console port; change those to match.

Other S3 boards have their own file in `boards/`, which the build adds on top
of `sdkconfig.defaults`: `xiao_esp32s3_sense` and `esp32s3_cam`, for the generic
ESP32-S3-CAM boards that copy Freenove's ESP32-S3 WROOM CAM. That one uses the
S3-EYE's camera pins and has no microphone. Give each board its own build
folder and sdkconfig so their builds don't overwrite each other:

    idf.py -B build-xiao -D SDKCONFIG=$PWD/sdkconfig.board-xiao \
           -D BITBANG_BOARD=xiao_esp32s3_sense flash monitor

Tested: the S3-EYE and the XIAO, camera and microphone, and an ESP32-S3-CAM,
camera. The others are not.

The classic ESP32-CAM (AI-Thinker's) has a board file too, `esp32cam`, and needs
`-D IDF_TARGET=esp32` as well, since `sdkconfig.defaults` names the S3. It
works with one viewer at about 250 KB/s, against the S3's 290. See the file
for what was measured.

`BITBANG_BOARD` takes several names, comma-separated, layered in order. If the
boot log says `chip revision: v3.x`, add the `esp32_rev3` overlay for about
16 KB more internal RAM; the image then refuses to boot on an older chip:

    idf.py -B build-esp32cam -D SDKCONFIG=$PWD/sdkconfig.board-esp32cam \
           -D IDF_TARGET=esp32 -D BITBANG_BOARD=esp32cam,esp32_rev3 flash monitor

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

- `main/bitbang_camera_main.c`: startup, the update probation, and a memory
  report every ten seconds.
- `main/camera_server.c`: an ordinary `esp_http_server` camera server -- the
  page, `/capture`, `/stream`, `/stats` -- plus the `cam` stream.
- `main/camera_settings.c`: the sensor's controls as a settings table.
- `main/audio_stream.c`: the microphone.
- `main/board.c`: the boards, chosen at boot by the `camera.board` setting
  (Camera tab), so one image serves every board of its chip; with nothing
  stored, the board chosen in menuconfig.
