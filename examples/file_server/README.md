# file_server

ESP-IDF's own `file_serving` example, reachable from anywhere. Browse the
files on the device, download them, upload new ones and delete them, from any
browser, with the server code nearly as it ships in ESP-IDF.

This is the case for existing code: an `esp_http_server` program works over
bitBang without being rewritten. `main/file_server.c` and `main/mount.c` come
from `examples/protocols/http_server/file_serving`. The few changes are each
marked "Added to the upstream example". Only one is for bitBang: keeping the
server's handle where `main` can pass it on. The others add file types and
turn off Nagle on real sockets.

## Build and flash

    idf.py build flash monitor

Flashing also writes a 1 MB SPIFFS partition built from `spiffs_image/`: a
page and two images to start with.

The defaults are for an ESP32-S3-EYE (`sdkconfig.defaults`). For another
board, change the target, flash size, PSRAM mode and console port there.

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

The code after `#` is what grants access. The owner link can also change the
device's settings and update its firmware; the share link can't. But the
files are the app's, not bitBang's, so either link can upload and delete
them. Share accordingly.

The URL opens the directory listing. From there:

- click a file to download it; `index.html` is a page that loads the two
  images
- upload with the form at the top, up to 200 KB per file (the upstream
  limit)
- delete with the button beside each file

The settings page (`/*settings`) and the device's log (`/*console`) come with
bitBang. The file server's `/*` wildcard does not hide them.

## What bitBang adds

`main/bitbang_file_server_main.c`, in order:

1. `bitbang_init` brings up NVS, the device's identity and Wi-Fi.
2. The upstream code mounts SPIFFS at `/data` and starts its server.
3. `bitbang_start(example_file_server_handle)` connects and serves, putting
   each browser request straight into that server with no socket in between.

`example_file_server_handle` is one of the marked additions: the upstream
example keeps its server handle to itself.

## The socket path

The other way in is a loopback socket to `127.0.0.1:80`. Measured on an
ESP32-S3, it cost about 250 ms per request until Nagle was turned off, which
is why the direct path is the default. To try it anyway, turn on "Bridge
requests over a loopback socket" under bitBang > Diagnostics in menuconfig. Code
that calls `send()` or `recv()` on a request's socket, which the direct path
does not have, needs it for good: pass `NULL` to `bitbang_start` instead.
