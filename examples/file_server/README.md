# file_server

This is a bitBang version of ESP-IDF's own `file_serving` example.
It shows that you can take an existing program that uses `esp_http_server` and
[convert it to bitBang](../../docs/api.md#serving-pages) with just a few extra lines of code. 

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

The settings page (`/*settings`) and the device's log (`/*console`) come with
bitBang. The file server's `/*` wildcard [does not hide them](../../docs/api.md#reserved-paths).

## What bitBang adds

`main/bitbang_file_server_main.c`, in order:

1. `bitbang_init` brings up NVS, the device's identity and Wi-Fi.
2. The upstream code mounts SPIFFS at `/data` and starts its server.
3. `bitbang_start(example_file_server_handle)` connects and serves, putting
   each browser request straight into that server with no socket in between.

`example_file_server_handle` is one of the marked additions: the upstream
example keeps its server handle to itself.

