# hello

The smallest bitBang device worth having: a page of its own, an LED you can
switch from anywhere, and the free memory, which changes by itself. Start
here, and copy it to start your own.

## Build and flash

    idf.py build flash monitor

That builds for the ESP32-S3. For the original ESP32:

    idf.py -B build-esp32 -D SDKCONFIG=$PWD/sdkconfig.board-esp32 \
           -D IDF_TARGET=esp32 build flash monitor

(`sdkconfig.board-*` is kept out of git: it holds your Wi-Fi password.)

One image per chip, for any board with that chip and PSRAM; hello uses no
pin of its own. The chip's settings are bitBang's, at the repo root:
`sdkconfig.generic.esp32s3` (octal PSRAM, console on the chip's USB port)
and `sdkconfig.generic.esp32` (console on UART0). A board without PSRAM
can't run bitBang, and an S3 with quad PSRAM needs an image built for it.

For Wi-Fi, either put your network in `sdkconfig.defaults.local`:

    cp sdkconfig.defaults.local.example sdkconfig.defaults.local
    $EDITOR sdkconfig.defaults.local

or leave it out. With no network to join, the device opens an access point
named `bitbang-` and four characters of its ID. Join it from a phone, pick a
network on the page that opens, and the device remembers it.

## Opening it

The monitor prints the device's two links in a box once it registers,

    +---------------------------------------------------------------------------------+
    |  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
    |  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
    +---------------------------------------------------------------------------------+

followed, the first time after each boot, by the owner link as a QR code to
scan with a phone (drawn for a dark terminal; turn it off with "Print a QR
code of the owner link" under bitBang in menuconfig).

Open either one anywhere. The code after `#` is what grants access. The owner
link can change anything, firmware updates included, so keep it to yourself.
The share link uses the device but can't change or maintain it, so it's the
one to hand out, to people who should have the device.

The page has a Settings link. The settings page has a Hello tab with the free
memory and the board's LED, beside bitBang's own Device tab (address, Wi-Fi,
memory, log level). The device's log is at `/*console`.

## The LED

The LED switch is this example's (`main/led.c`), on the Hello tab. Its pin is
the `led.pin` setting, with `led.active_low` for an LED that lights when its
pin is low and `led.open_drain` for one a pin driven high could burn (the
ESP32-S3-EYE's). The web installer sets them for the board picked; for an
`idf.py` build they default to `HELLO_LED_GPIO` and `HELLO_LED_ACTIVE_LOW` in
menuconfig (bitBang hello). With no pin, the default, the switch greys out
with "no LED pin set" beside it. The switch is saved, so the LED comes back as
it was after a restart.

## What is in it

`main/hello_main.c`, about 70 lines of code, in the order every bitBang sketch
follows:

1. `bitbang_init` brings up NVS, the device's identity and Wi-Fi, and returns
   once there is an address.
2. An ordinary `esp_http_server` serves the page.
3. Two settings tables register the free memory and the board's LED, both on
   the Hello tab.
4. `bitbang_start(handle)` connects and serves. Passing the server's handle
   puts browser requests straight into it, with no socket in between.

The settings page, the console and Wi-Fi setup come with bitBang; nothing
here builds them. For every kind of setting bitBang can show, see
`examples/settings_tour`.

The monitor prints free memory every ten seconds. On the ESP32-S3-EYE, about
89 KB of internal RAM is free at the lowest with a session open.
