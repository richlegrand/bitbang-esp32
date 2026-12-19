# hello

The smallest bitBang device worth having: a page of its own, an LED you can
switch from anywhere. Start
here, and copy it to create [your own bitBang application](../../docs/api.md#adding-bitbang-to-a-project).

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

## The LED

The LED switch needs your board's LED pin. Set it in menuconfig under
`bitBang hello`; until then the switch is greyed out.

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
