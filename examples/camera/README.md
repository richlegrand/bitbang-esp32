# camera

![The camera example](../../docs/media/camera.webp)

This example is a simple demo of [motion JPEG video streaming](../../docs/streams.md#the-camera-example), settings module, and console. 
It's been tested on the ESP32-S3-EYE, ESP32-CAM, ESP32-S3-CAM, and XIAO ESP32S3 Sense.

## Configure, build, flash, and run

Set your chip (`esp32s3`, or `esp32` for the ESP32-CAM and ESP-WROVER-KIT), then
configure your board type in menuconfig

    idf.py set-target esp32s3
    idf.py menuconfig

under `bitBang camera→Board`.

For Wi-Fi, you can either configure your network in menuconfig under
`bitBang→Wi-Fi`

or leave it out. With no network to join, the device opens [an access point](../../docs/api.md#wi-fi-provisioning)
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

After you've configured, plug your board in and run 

    idf.py build flash monitor

The monitor prints [the device's two links](../../docs/api.md#the-devices-links) and a QR code once it registers,

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

Scan the QR code or copy the owner link and bring it up in a browser. 

### Boards

| Board | Chip | Camera | Microphone | Screen | Tested |
|---|---|---|---|---|---|
| Espressif ESP32-S3-EYE | `esp32s3` | yes | I2S | 240x240 | yes |
| Seeed Studio XIAO ESP32S3 Sense | `esp32s3` | yes | PDM | | yes |
| Freenove-style ESP32-S3-CAM | `esp32s3` | yes | | | camera |
| AI-Thinker ESP32-CAM | `esp32` | yes | | | yes |
| ESP-WROVER-KIT | `esp32` | yes | | | no |
| Custom: yours, pins in menuconfig | either | | | | |


## The microphone

On in this example's `sdkconfig.defaults` ("Capture the microphone and send it
as cam/audio" under bitBang camera in menuconfig). Audio is u-law over its own
data channel, and once a second the log shows its level, which tells a dead
microphone from a transport problem. Each board in `main/board.c` says which
microphone it has: the S3-EYE's I2S one, the XIAO's PDM one, or none. The XIAO's samples go through a DC-blocking filter first,
since this chip's PDM receiver has no high-pass of its own.

## Updating the firmware

[Open `/*ota`](../../docs/ota.md#the-update-page) on the device.

Expect the upload to be slow while video is playing: the two share one
connection.

## What is in it

- `main/camera_main.c`: main code
- `main/camera_server.c`: an ordinary `esp_http_server` camera server -- the
  page, `/capture`, `/stream`, `/stats` -- plus the `cam` stream.
- `main/camera_settings.c`: the sensor's controls as a settings table.
- `main/audio_stream.c`: the microphone.
- `main/flash.c`: the flash LED (ESP32-CAM).
- `main/display.c`: the screen (ESP32-S3-EYE).
- `main/board.c`: board-specific values.
