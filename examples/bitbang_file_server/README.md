# bitbang_file_server

ESP-IDF's own `file_serving` example, reachable from anywhere. Browse the
files on the device, download them, upload new ones and delete them, from any
browser, with the server code nearly as it ships in ESP-IDF.

This is the case for existing code: an `esp_http_server` program works over
BitBang without being rewritten. `main/file_server.c` and `main/mount.c` come
from `examples/protocols/http_server/file_serving`. The few changes are each
marked "Added to the upstream example". Only one is for BitBang: keeping the
server's handle where `main` can pass it on. The others add file types,
turn off Nagle on real sockets, and add the `/bench` page below.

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

The monitor prints the device's URL once it registers:

    I (22663) bitbang_file_server: open https://test.bitba.ng/<uid>#<code>

The access code after `#` is what grants access, and anyone with it can
upload and delete files, so share it accordingly.

The URL opens the directory listing. From there:

- click a file to download it; `index.html` is a page that loads the two
  images
- upload with the form at the top, up to 200 KB per file (the upstream
  limit)
- delete with the button beside each file

The settings page (`/*settings`) and the device's log (`/*console`) come with
BitBang. The file server's `/*` wildcard does not hide them.

## What BitBang adds

`main/bitbang_file_server_main.c`, in order:

1. `bitbang_init` brings up NVS, the device's identity and Wi-Fi.
2. The upstream code mounts SPIFFS at `/data` and starts its server.
3. `bitbang_start(example_file_server_handle)` connects and serves, putting
   each browser request straight into that server with no socket in between.

`example_file_server_handle` is one of the marked additions: the upstream
example keeps its server handle to itself.

## Measuring the hop

`main/loopback_bench.c` times the other way in, through a loopback socket to
`127.0.0.1:80`, at boot and again whenever you open `/bench` during a session.
It is what showed that the socket costs about 250 ms per request until Nagle
is turned off, and why the direct path is the default.

To use the socket path anyway, turn off "Inject requests into esp_http_server
directly" under BitBang file server in menuconfig. That is for code that calls
`send()` or `recv()` on a request's socket, which the direct path does not
have.
