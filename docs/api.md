# The bitBang API

How to start bitBang, configure it, serve pages, handle Wi-Fi, and give out
the device's links. Settings, the console, streams and updates have guides of
their own: [settings.md](settings.md), [console.md](console.md),
[streams.md](streams.md) and [ota.md](ota.md). Every build option is in
[configuration.md](configuration.md).

## Adding bitBang to a project

If your app already serves its pages with `esp_http_server`, adding bitBang
doesn't change them. You add the component, call `bitbang_init` at startup,
and pass your server's handle to `bitbang_start`, which hands browser
requests straight to your handlers ([Serving pages](#serving-pages)). An app
without a web server can still use the settings page and console that come
with bitBang.

You'll need:

- ESP-IDF v5.5 or later.
- An ESP32 or ESP32-S3 **with PSRAM**: an ESP32 WROVER module or the
  ESP32-CAM; an ESP32-S3 with octal PSRAM (N8R8 modules, the ESP32-S3-EYE,
  the XIAO ESP32S3 Sense). Boards without PSRAM can't run it.
- 4 MB of flash or more. A bitBang image is 1.7 to 1.9 MB, larger than
  ESP-IDF's default partition tables allow.

Then:

1. **Add the component,** and let ESP-IDF download it. A new project targets
   the original ESP32; for an S3, run `idf.py set-target esp32s3` first.

       idf.py add-dependency "richlegrand/bitbang"
       idf.py reconfigure

2. **Copy its settings and a partition table** next to your top-level
   `CMakeLists.txt`:

       cp managed_components/richlegrand__bitbang/sdkconfig.bitbang* .
       cp managed_components/richlegrand__bitbang/partitions/ota_4mb.csv partitions.csv

   `sdkconfig.bitbang` has the settings bitBang can't work without, and the
   tuning it was measured with; `sdkconfig.bitbang.esp32s3` is read by itself
   on an S3. The partition table has two app slots, so the device can be
   [updated from the browser](ota.md), and a core dump partition for
   [crash reports](console.md#the-crash-after-a-reset). On
   8 MB of flash, take `ota_8mb.csv` instead.

3. **List the settings first** in your top-level `CMakeLists.txt`, before
   `project.cmake`, so your own file overrides them:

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

   With 8 MB, `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y` instead. An ESP32-S3 with
   octal PSRAM also needs `CONFIG_SPIRAM_MODE_OCT=y`.

5. **Require the component** in your main component's `CMakeLists.txt`, plus
   the component of each other bitBang header you include, such as
   `bitbang_settings` ([Headers](#headers)):

   ```cmake
   idf_component_register(
       SRCS "main.c"
       INCLUDE_DIRS "."
       REQUIRES bitbang esp_http_server
   )
   ```

6. **Call two functions** ([Lifecycle](#lifecycle)):

   ```c
   bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
   ESP_ERROR_CHECK(bitbang_init(&cfg));          /* NVS, identity, Wi-Fi */

   /* start esp_http_server and register your pages, as always */

   ESP_ERROR_CHECK(bitbang_start(server));       /* connect and serve */
   ```

7. **Delete any generated `sdkconfig`,** so the defaults are read, then build
   and flash. A build missing a setting bitBang can't work without stops with
   an `#error` naming it. [configuration.md](configuration.md) lists every
   option, and what `sdkconfig.bitbang` sets and why.

### From a clone

To build against a checkout of this repository instead of the registry
([CONTRIBUTING.md](../CONTRIBUTING.md#building-from-a-clone)), skip step 1
and the settings copy in step 2: `bitbang.cmake` adds the components and
names the settings file. Copy the partition table from the clone's
`partitions/`, and step 3 becomes:

```cmake
include(path/to/bitbang-esp32/bitbang.cmake)
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
```

## Headers

| Header | Component | For |
|---|---|---|
| `bitbang.h` | `bitbang` | Starting bitBang, Wi-Fi, the device's links |
| `bitbang_settings.h` | `bitbang_settings` | Settings and the settings page |
| `bitbang_console.h` | `bitbang_console` | The log backlog and console page |
| `bitbang_stream.h` | `bitbang_stream` | Data channels of your own, such as video |
| `bitbang_ota.h` | `bitbang_ota` | Firmware updates |

These five headers are the API. A function in them marked "Internal" is for
bitBang's own components, not your code. `bitbang_settings.h` includes
`bitbang_access.h`, which defines the access bits a settings row can require
([Access bits](#access-bits)). The components `bitbang_signaling` and
`bitbang_httpd` are internal, and the `bitbang` component brings them in for
you.

## Lifecycle

An app makes two calls, with its own setup between them:

```c
bitbang_init(&cfg);              /* NVS, identity, network */
/* start your server, register streams and settings */
bitbang_start(server);           /* declare channels, connect, serve */
```

It takes two calls because the WebRTC data channels, one per stream, must
all be declared before the first browser connects, and an app can only
register its streams once the network is up.

### bitbang_init

```c
esp_err_t bitbang_init(const bitbang_config_t *cfg);
```

`cfg` is the configuration ([bitbang_config_t](#bitbang_config_t)). Passing
NULL for `cfg` is the same as passing `BITBANG_CONFIG_DEFAULT()`.
`bitbang_init` copies the struct, but not the strings it points to, so those
must outlive the call.

`bitbang_init` does, in order:

1. Initializes NVS with `nvs_flash_init()`. It never erases NVS: if
   `nvs_flash_init()` reports `ESP_ERR_NVS_NO_FREE_PAGES` or
   `ESP_ERR_NVS_NEW_VERSION_FOUND`, `bitbang_init` returns that error to you.
   An app that keeps nothing of its own in NVS can call `bitbang_nvs_init()`
   before `bitbang_init`, which erases in those cases
   ([Utilities](#utilities)).
2. Loads the device's identity from NVS, or on a blank device generates one
   (an RSA-2048 key).
3. Brings up the network. With `cfg->netif` NULL, bitBang starts Wi-Fi itself,
   and opens the setup access point if it can't get online
   ([Wi-Fi provisioning](#wi-fi-provisioning)). With `cfg->netif` set, it uses the network the app
   already started.

`bitbang_init` returns once the device has an IP address. When bitBang owns
Wi-Fi and the device has no network yet, that means waiting until someone
gives it one through the setup access point.

| `bitbang_init` returns | When |
|---|---|
| `ESP_OK` | The device has an address. |
| `ESP_ERR_INVALID_STATE` | `bitbang_init` was already called. |
| `ESP_ERR_INVALID_ARG` | `cfg->ap_password` is set but isn't 8 to 63 characters. |
| an NVS error | `nvs_flash_init()` failed (see step 1). |

After `bitbang_init` returns, the app starts its `esp_http_server` and
registers its streams ([streams.md](streams.md)) and settings
([settings.md](settings.md)). The functions that return the device's links
([Getting the links](#getting-the-links)) work from here on.

### bitbang_start

```c
esp_err_t bitbang_start(void *local_server);
```

`local_server` is the app's `esp_http_server` handle. bitBang passes browser
requests for the app's paths straight into that server. With
`local_server` NULL, bitBang sends them over a loopback socket instead, to
any HTTP server, or, with `cfg->bridge` false, answers them with 404. See
[Serving pages](#serving-pages) for all three.

`bitbang_start` does, in order:

1. Declares the control channel and one data channel per registered stream.
   A stream registered after this never gets a channel.
2. Starts the KVS WebRTC app, with data channels only, and its `kvs_webrtc`
   log tag held at WARN (unless `BITBANG_KVS_DEBUG_LOG` is set).
3. Starts watching the connection to the signaling server: at each
   registration it prints the links, then calls `cfg->on_state`.
4. Starts the console (if `cfg->console`) and registers the Device tab of the
   settings page (if `cfg->settings`), with Wi-Fi rows when bitBang owns
   Wi-Fi.
5. Starts passing browser requests to `local_server`
   ([Serving pages](#serving-pages)).
6. Starts the task that connects to the signaling server.

`bitbang_start` returns as soon as that task starts, without waiting for the
connection. It returns `ESP_ERR_INVALID_STATE` if `bitbang_init` hasn't been
called. The device is reachable once `cfg->on_state` reports
`BITBANG_STATE_CONNECTED` ([Callbacks](#callbacks)).

### The hello example

`examples/hello/main/hello_main.c`, trimmed. It has three parts: its own
page, a settings table, and `app_main`.

The page is an ordinary `esp_http_server` with one handler. Its HTML links to
`/*settings`, bitBang's settings page:

```c
static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
}

static httpd_handle_t page_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
    return server;
}
```

The settings table for the hello example has one row, the free internal
heap. The row has a getter and no setter, so it is readonly, and is marked
`live`, so the settings page keeps re-reading it. The row shows on the
settings page's `Hello` tab ([settings.md](settings.md)):

```c
static long free_get(void)
{
    return (long) heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
}

static const bitbang_setting_t SETTINGS[] = {
    { .key = "free_heap", .type = BITBANG_SETTING_INT, .group = "Hello",
      .name = "Free memory", .unit = "bytes", .live = true,
      .get_int = free_get },
};
```

`app_main` puts them together, in the order [Lifecycle](#lifecycle) gives:

```c
void app_main(void)
{
    ESP_ERROR_CHECK(bitbang_nvs_init());   /* bitbang_init won't erase */

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));   /* returns with an address */

    httpd_handle_t page = page_start();
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));
    ESP_ERROR_CHECK(led_register_settings());   /* the board's LED, led.c */

    ESP_ERROR_CHECK(bitbang_start(page));  /* requests go straight into page */
}
```

`led.c` adds a second table on the same tab: a switch for the board's LED
(`led.on`), and how it's wired (`led.pin`, `led.active_low`,
`led.open_drain`).

## bitbang_config_t

The configuration `bitbang_init` takes. Start from `BITBANG_CONFIG_DEFAULT()`
and change the fields you need:

```c
bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
cfg.on_state = on_state;        /* know when the device is online */
cfg.ap_password = "label-on-the-box";
ESP_ERROR_CHECK(bitbang_init(&cfg));
```

Don't start from a zeroed struct: zero turns off `console`, `settings`,
`bridge`, `print_url` and `print_qr`, which `BITBANG_CONFIG_DEFAULT()` turns
on.

### Network and setup

The `bitbang_config_t` field `netif` decides who runs the network:

- **`netif` NULL** (the default): bitBang owns Wi-Fi. `bitbang_init` calls
  `esp_netif_init`, `esp_event_loop_create_default` and
  `esp_netif_create_default_wifi_sta` itself, so don't create the default
  event loop first. It joins the stored network, adds the Wi-Fi rows to the
  Device tab, and opens a setup access point when it can't get online
  ([Wi-Fi provisioning](#wi-fi-provisioning)). Every example works this way.
- **`netif` set to your `esp_netif_t`**: the network is already up, such as Ethernet or Wi-Fi
  your app provisions itself, and bitBang touches nothing. It's a pointer
  rather than a flag because ESP-IDF's default Wi-Fi station can only be
  created once, so bitBang needs the one you made.

When bitBang owns Wi-Fi, four more fields shape the setup access point, which
a phone joins to give the device a network. They're ignored when `netif` is
set.

| Field | Default | Meaning |
|---|---|---|
| `ap_ssid` | NULL | Its name. NULL: `bitbang-` and four characters of the UID. |
| `ap_password` | NULL | 8 to 63 characters for WPA2-PSK. NULL or empty: open, which only lets someone in range give the device a network; the portal shows no link and grants no access. A product prints a password on its label. |
| `ap_after_ms` | 0 | How long the network can be missing, at boot or after it drops, before the access point opens. 0: five minutes, so a router that lost power with the device can come back first. |
| `on_net` | NULL | Network state as it changes, for a board with a screen or LED. |

```c
typedef void (*bitbang_net_cb_t)(bitbang_net_state_t state,
                                 const bitbang_net_info_t *info, void *user);
```

| State | Meaning |
|---|---|
| `BITBANG_NET_CONNECTING` | Trying the stored network |
| `BITBANG_NET_CONNECTED` | Has an address |
| `BITBANG_NET_PROVISIONING` | Access point and portal up |
| `BITBANG_NET_APPLYING` | Trying a network staged on the Device tab |

`info->ap_ssid`, `ap_ip` and `ap_url` are set while the access point is up.
`ap_url` is `http://192.168.4.1/`, or port 8080 after boot. Called from
`bitbang_init` and later from Wi-Fi tasks, with `observer_user` as `user`.
The camera example uses `PROVISIONING` to show the access point's name and a
Wi-Fi QR code on its screen.

### Modules

These fields decide what `bitbang_start` starts. They don't change what is
linked into the image; for that, see [configuration.md](configuration.md).

| Field | Default | Meaning |
|---|---|---|
| `console` | true | Start the console ([console.md](console.md)). |
| `settings` | true | Serve the settings page and register its Device tab. Your own settings tables still work from code with it off. |
| `bridge` | true | Pass browser requests for your app's paths to your server. False: those requests get a 404, while bitBang's own paths ([Reserved paths](#reserved-paths)) still work. |
| `bridge_host`, `bridge_port` | `127.0.0.1`, 80 | Where loopback mode sends requests ([Serving pages](#serving-pages)). |

### Callbacks

Three optional callbacks report what bitBang is doing. Each gets
`cfg.observer_user` as its `user` argument.

| Field | Called with | When |
|---|---|---|
| `on_state` | `bitbang_state_t state, void *user` | The connection to the signaling server changes: `BITBANG_STATE_CONNECTING`, `BITBANG_STATE_CONNECTED` (registered, so the device is reachable), `BITBANG_STATE_DISCONNECTED`. From `bitbang_start` on. |
| `on_message` | `const char *json, size_t len, void *user` | Each control message the signaling server sends the device, as JSON, not NUL-terminated. From `bitbang_start` on. For debugging. |
| `on_net` | `bitbang_net_state_t state, const bitbang_net_info_t *info, void *user` | The network changes, when bitBang owns Wi-Fi ([Network and setup](#network-and-setup)). From inside `bitbang_init`. |

bitBang handles all of these events itself, so the callbacks only observe.
The usual use is a status display, as in the camera example
(`examples/camera/main/camera_main.c`):

```c
static void on_state(bitbang_state_t state, void *user)
{
    switch (state) {
    case BITBANG_STATE_CONNECTED:    display_link();       break;
    case BITBANG_STATE_CONNECTING:
    case BITBANG_STATE_DISCONNECTED: display_connecting(); break;
    }
}

/* in app_main */
cfg.on_state = on_state;
```

### Other fields

| Field | Default | Meaning |
|---|---|---|
| `connect_timeout_ms` | 0 (10 s) | Network timeout for the WebSocket to the signaling server: how long a read or write on it may take. |
| `print_url` | true | At each registration, print both links to the serial port ([Getting the links](#getting-the-links)). |
| `print_qr` | `CONFIG_BITBANG_URL_QR` | At the first registration after boot, also print the owner link as a QR code. |
| `pin` | NULL | The PIN. NULL: use `CONFIG_BITBANG_PIN`. `""`: no PIN. See [PIN](#pin). |
| `own_acceptance` | false | The app, not bitBang, decides when an update is good ([ota.md](ota.md#probation-and-acceptance)). |

The signaling server's host is not a field; it's `CONFIG_BITBANG_SERVER`.

### PIN

A PIN is an optional second factor on top of the link: with a PIN set, a
browser that opens either link must also enter the PIN before the device
does anything for it. It works the same way as the bitBang CLI's `-pin`.

There are three places to set the PIN, and the first one set wins:

1. **`cfg.pin`**, in code. `""` means no PIN. With `cfg.pin` set, the PIN row
   on the Device tab is readonly.
2. **The Device tab**, the PIN row, which the owner can change without a
   rebuild. A PIN set there is saved, and "Restore defaults" goes back to
   the menuconfig one.
3. **`CONFIG_BITBANG_PIN`**, in menuconfig. This PIN is stored in the image in
   plain text, so set it from an untracked file (such as
   `sdkconfig.defaults.local`), or use one of the other two.

What happens with a PIN set:

- When a browser connects, the page asks for the PIN. Until the right PIN
  arrives, the device drops everything else that browser sends: page
  requests, stream subscriptions, console input.
- The device answers each wrong PIN after a 2 s pause, and closes the
  session on the third.
- The page keeps a PIN that worked in the tab's `sessionStorage`, so a
  reconnect or reload doesn't ask again. A new tab does.
- The device keeps only the PIN's SHA-256, and compares in constant time.
- A change to the PIN applies to browsers that connect afterwards. Sessions
  already open aren't asked again.

There is one PIN per device; the CLI's per-path PINs aren't supported currently.

## Utilities

```c
esp_err_t   bitbang_nvs_init(void);
const char *bitbang_build_id(void);
void        bitbang_log_heap(const char *tag);
```

`bitbang_nvs_init` calls `nvs_flash_init()`. If that reports
`ESP_ERR_NVS_NO_FREE_PAGES` or `ESP_ERR_NVS_NEW_VERSION_FOUND`,
`bitbang_nvs_init` erases the NVS partition and initializes it again. Use it
in an app that keeps nothing in NVS except bitBang's own identity and
settings, and call it before `bitbang_init`, which never erases NVS. An erase
loses the device's identity, so the device gets a new UID and new links.

`bitbang_build_id` returns the first 16 hex digits of the running image's ELF
SHA-256. It changes every time the image is linked, unlike the compile time in
ESP-IDF's boot banner, so logging it at boot (the hello example does) shows
whether a new flash took.

`bitbang_log_heap` logs one line at INFO, under the log tag `tag`: internal
RAM free of total, and its largest free block; then PSRAM free of total, and
its low-water mark. For internal RAM it reports the largest free block rather
than `heap_caps_get_minimum_free_size`, because that function sums each
region's own low point, which can be far below anything the device actually
reached.

## Serving pages

When a browser opens one of the device's links, every request for a path of
the app's own (`/`, `/index.html`, `/api/status`, ...) arrives over WebRTC,
and bitBang hands it to the app's web server. The app serves its pages the
usual way, with an `esp_http_server` and its handlers, as on a LAN. bitBang's
own paths ([Reserved paths](#reserved-paths)) are answered by bitBang before
that and never reach the app's server.

How bitBang hands a request to the app's server depends on the
`bitbang_config_t` field `bridge` and the `local_server` argument of
`bitbang_start`:

| `cfg.bridge` | `local_server` | Mode | What happens to a request for an app path |
|---|---|---|---|
| true | the app's `httpd_handle_t` | Direct | bitBang injects it into that `esp_http_server`, with no socket. |
| true | NULL | Loopback | bitBang sends it over TCP to `cfg.bridge_host:cfg.bridge_port`, by default `127.0.0.1:80`, the device itself. |
| false | either | Reserved only | bitBang answers it with 404. |

Direct mode is the usual one, and what the examples use:

```c
httpd_handle_t server = NULL;
ESP_ERROR_CHECK(httpd_start(&server, &hcfg));
/* register your handlers */
ESP_ERROR_CHECK(bitbang_start(server));
```

**Direct** is the fast path. The app's server still listens on its port as
well, so the same pages also work on the LAN by IP address. An injected
request has no socket, so a handler that calls `send()` or `recv()` on
`httpd_req_to_sockfd()` fails with `ENOTSOCK`. An app with such a handler
passes NULL to `bitbang_start` and uses loopback mode.

**Loopback** works with any HTTP server listening on the device, not just
`esp_http_server`, at a cost: on an ESP32-S3, about 250 ms per request and
a ceiling near 350 KB/s. `BITBANG_HTTPD_LOOPBACK` in menuconfig forces
loopback mode even when `bitbang_start` is given a handle, to tell a problem
in direct mode from one in the app.

**Reserved only** suits a device whose whole interface is bitBang's own
pages, such as the settings page or the console: set `cfg.bridge = false` and
call `bitbang_start(NULL)`.

In direct mode, `bitbang_start` also registers a `/favicon.ico` handler on the
app's server, which answers 204 so browsers stop asking. A favicon handler the
app registers before calling `bitbang_start` wins. To add one after,
`httpd_unregister_uri` bitBang's first. The handler takes one of the server's
`max_uri_handlers` slots, so size the table one bigger than the app's own
handlers; without a free slot, ESP-IDF logs "no slots left for registering
handler" and `/favicon.ico` answers 404.

### Your own files, compressed

An app's pages can live as ordinary files (`index.html`, `app.js`,
images) in a folder of its component, and be compiled into the firmware. This
is how bitBang ships its own pages. It takes three pieces: one at build time,
two in C.

**At build time: `bitbang_embed_web`**, a CMake function bitBang provides.
Any component that depends on bitBang can call it in its `CMakeLists.txt`,
after `idf_component_register`. From the waveforms example,
`examples/waveforms/main/CMakeLists.txt`:

```cmake
idf_component_register(SRCS "io_main.c" ... INCLUDE_DIRS "." REQUIRES bitbang ...)

bitbang_embed_web(waveforms DIR web)   # every file under main/web/, subfolders too
```

The first argument, `waveforms`, is a prefix you choose; it names the C
function generated below. `DIR` is the folder, relative to the component
(default `web`). At each build, `bitbang_embed_web` turns every file in the
folder into C data and compiles it into the component. Text files (HTML, JS,
CSS, JSON, SVG) are stored gzipped, typically a third of their size; a file
that gzip doesn't shrink by at least a tenth (JPEG, PNG, fonts, audio) is
stored as it is. Adding or removing a file needs no CMake change: the folder
is read again whenever it changes. The known types are `.html`, `.js`,
`.mjs`, `.css`, `.json`, `.txt`, `.svg`, `.png`, `.jpg`, `.gif`, `.webp`,
`.ico`, `.woff2`, `.mp3` and `.wav`; any other file stops the build.

**In C: `BITBANG_WEB(<prefix>)`** declares the generated lookup function,
`<prefix>_web_find`. **`bitbang_send_web`** sends a file found through it.
From `examples/waveforms/main/io_main.c`:

```c
#include "bitbang.h"

BITBANG_WEB(waveforms)        /* declares waveforms_web_find */

static esp_err_t index_get(httpd_req_t *req)
{
    return bitbang_send_web(req, waveforms_web_find, "index.html");
}
```

`index_get` is an ordinary `esp_http_server` handler, registered for `/` as
usual.

```c
esp_err_t bitbang_send_web(httpd_req_t *req, bitbang_web_fn find, const char *name);
```

`bitbang_send_web` sends the whole file named `name`, with its
Content-Type, and with `Content-Encoding: gzip` when the file is stored
gzipped, so the browser decompresses it and the device never does. `name` is
the file's path under the folder, such as `index.html` or
`images/photo.jpg`. Headers the handler sets before the call, such as
`Cache-Control`, go out with the file. For a name that isn't in the folder,
`bitbang_send_web` answers 404 and returns `ESP_ERR_NOT_FOUND`.

The compression happens once, on your computer, when you build:
`bitbang_embed_web` runs a Python script (`web_embed.py`, in `bitbang_httpd`)
that gzips each file. The device stores the gzipped bytes and sends them
exactly as stored, marked `Content-Encoding: gzip`, and the browser unzips
them. The device never compresses or decompresses anything, so serving a
compressed file costs it no CPU or RAM.

Because the files are part of the app image, an update replaces the pages
and the firmware they talk to together, and a rollback restores both.

For a handler that answers with JSON rather than a file, `bitbang.h` also
has:

```c
esp_err_t bitbang_send_json(httpd_req_t *req, cJSON *o);
```

`bitbang_send_json` sends the cJSON object `o` as the whole response, as
`application/json` with `Cache-Control: no-store`, then deletes `o`. A NULL
`o`, or one that can't be printed, answers 500.

### Reserved paths

bitBang answers these before bridging, in every mode, so your server never
sees them; don't register handlers under `/__bitbang/` or `/__bitbang__/`.
Every other path goes to your app, and needs `BB_ACCESS_APP`, which both
links have.

| Path | Methods | What | Answered by | Needs |
|---|---|---|---|---|
| **Pages** | | | | |
| `/*settings` | GET, HEAD | Settings page ([settings.md](settings.md)) | device, `settings.html` | any link; rows filtered by access |
| `/*console` | GET, HEAD | Console page ([console.md](console.md)) | device, `console.html` | any link; the console itself needs `BB_ACCESS_CONSOLE` |
| `/*ota` | GET, HEAD | Update page ([ota.md](ota.md)) | device, `ota.html` | any link; updating needs `BB_ACCESS_OTA` |
| `/*<name>` | GET, HEAD | `<name>.html` from bitBang's web files; your app's path if there is none | device | |
| **Endpoints** | | | | |
| `/__bitbang/settings` | GET | The declaration (JSON); `?rev=`, `?g=`, `?export` | device | `BB_ACCESS_SETTINGS_READ` |
| | POST | A write or action; `?reset`, `?import` | device | per row; `BB_ACCESS_BACKUP` for import |
| `/__bitbang/console` | GET | The backlog (text); `?tail=` | device | `BB_ACCESS_CONSOLE` |
| | WebSocket | The live stream; `?tail=`, `?since=` | device | `BB_ACCESS_CONSOLE` |
| `/__bitbang/console/crash` | GET | The saved crash (JSON), or 404 | device | `BB_ACCESS_CONSOLE` |
| | POST | `{"seen":true}` marks it seen | device | `BB_ACCESS_CONSOLE` |
| `/__bitbang/ota` | GET | What's running (JSON) | device | `BB_ACCESS_OTA` |
| | POST | A new image, as the raw body | device | `BB_ACCESS_OTA` |
| `/__bitbang/access` | GET | This session's access, as names (JSON) | device | any link |
| `/__bitbang/<other>` | any | 404 | device | |
| **Browser files** | | | | |
| `/__bitbang__/bitbang.js` | GET, HEAD | The loader a page includes | device | any link |
| `/__bitbang__/<file>` | GET, HEAD | The panels and renderers it loads (`settings-panel.js`, `console-panel.js`, `stream-shim.js`, `render-mjpeg.js`, ...) | device | any link |
| **Runtime** | | | | |
| `/__bb/start` | GET | The connection frame | bitBang server | |
| `/__bitbang__/connection.js`, `runtime-common.js`, `device-shim.js`, `ws-shim.js`, `label-sw.js` | GET | The browser runtime and its service worker | bitBang server | |
| **Added to your server** | | | | |
| `/favicon.ico` | GET | 204, in direct mode, unless you registered one first | your `esp_http_server` | |

On the device's paths, any other method answers 405.

The runtime's paths never reach the device: the browser's service worker
tells them from the device's files by name.

### Dialogs

Don't use `alert()`, `confirm()` or `prompt()` in a device's pages. The
browser titles those dialogs with the device's origin
("2ofot6uywg6xgoeo.bitba.ng says"), and can offer to suppress them, after
which `confirm()` returns false without asking anyone. Use `BitBang.ask`
instead, which `bitbang.js` provides:

```html
<script src=/__bitbang__/bitbang.js></script>
```

```js
if (await BitBang.ask('Erase every recording?', { yes: 'Erase', danger: true })) {
  /* ... */
}
```

`BitBang.ask(question, opts)` shows `question` in a dialog drawn in the page,
and returns a promise that resolves to true for the yes button, or false for
the no button or Esc. `opts` is optional:

| `opts` field | Default | Meaning |
|---|---|---|
| `yes` | "Yes" | The yes button's label. |
| `no` | "Cancel" | The no button's label. |
| `danger` | false | Makes the yes button red, and focuses the no button. |

The dialog's colors follow the page's `color-scheme`; the CSS property
`--bb-accent` sets the yes button's color.

## Wi-Fi

This section applies when bitBang owns Wi-Fi, that is, when the
`bitbang_config_t` field `netif` is NULL ([Network and setup](#network-and-setup)).

### At boot

`bitbang_init` starts Wi-Fi as follows:

- It sets ESP-IDF's Wi-Fi storage to RAM, because bitBang keeps the network
  name and password in NVS itself, in its own `bb_wifi` namespace.
- It scans every channel and joins the strongest access point with the
  network's name (`WIFI_ALL_CHANNEL_SCAN`, `WIFI_CONNECT_AP_BY_SIGNAL`). ESP-IDF's
  default joins the first one it finds, which on a mesh network can be a
  distant node.
- It turns Wi-Fi power save off.
- It waits up to `cfg.ap_after_ms` for an IP address.

There are two networks it can try:

- **The stored network:** the one that last worked, which the Device tab can
  change (the `wifi.ssid` and `wifi.pass` settings).
- **The default network:** `CONFIG_BITBANG_WIFI_SSID` and
  `CONFIG_BITBANG_WIFI_PASSWORD`, set in menuconfig.

| Stored network | Default network | `bitbang_init` tries |
|---|---|---|
| none | set | the default |
| set | empty, or the same | the stored one |
| set | set, different | each in turn, switching every 30 s |

Whichever network connects becomes the stored one.

### Wi-Fi provisioning

If there is no network to try, or none connects within `cfg.ap_after_ms`, the
device opens its setup access point (channel 1, up to four phones at once)
while its station keeps trying, so it runs as access point and station at the
same time (AP+STA). A phone that joins the access point gets a captive portal,
a page for choosing a network and entering its password. The portal shows no
device link and grants no access to the device. Anyone in range of an open
access point can give the device a network, but nothing more.

Provisioning ends when a network chosen in the portal reaches the signaling
server (a TCP connection to port 443) and is stored, or when the stored or
default network comes back on its own.

If the network drops after boot and stays down for `cfg.ap_after_ms`, the same
access point and portal open again, in a task of their own, while the app
keeps running. The app's web server now holds port 80, so the portal moves to
port 8080. When `bitbang_start` was given the app's server handle, bitBang
also answers the phone's connectivity checks on that server with a redirect to
the portal, so the phone still shows its "sign in to network" page.

### From the Device tab

The owner can change the network from the settings page's Device tab. The
Network and Password rows are staged: editing them changes nothing until the
owner presses "Apply and reconnect". bitBang then tries the new network,
reporting `BITBANG_NET_APPLYING` to `cfg.on_net`. It stores the new network
only if the device reaches the signaling server on it, and otherwise goes back
to the old one. With nothing staged, "Apply and reconnect" drops the current
network and joins it again.

To test all of this, `BITBANG_WIFI_AP_TEST` in menuconfig erases the stored
network at every boot and opens the access point after 30 s.

## The device's links

Each bitBang URL has the following structure:

    https://<server>/<uid>#<code>

A device currently has two codes, owner and share.

- **Owner link** (owner code): "all access" including every setting, the
  console, restart, Wi-Fi and updates.
- **Share link** (share code): limited access, usually the pages and
  streams, reading the settings, and changing only rows marked `.guest`
  ([settings.md](settings.md)).

The owner can disable the share link on the Device tab: its sessions are
closed, it's refused until it's enabled again, and `bitbang_url()` returns an
empty string. `CONFIG_BITBANG_SHARE_LINK` off leaves only the owner link. A
[PIN](#pin), if set, is asked for on either link.

### From code to access

When a browser connects, it sends the code from the URL's fragment, encrypted
to the device's public key; the server never sees it. The device compares it
with both of its codes (in constant time), which gives the code's role, owner
or share. `bb_access_for_role()` turns the role into a 64-bit mask, and from
then on every check asks the mask, never the code. A code is just a mapping
to access bits. (The one exception: disabling the share link closes the
sessions that came in on the share code.)

Only the codes are stored, in NVS namespace `bitbang` beside the device's
private key: `ocode` the owner code and `code` the share code, 8 random bytes
each, as 11 base64url characters. The masks are not stored (for now); each
role's mask is fixed in firmware, `BB_ACCESS_ALL` for the owner and
`BB_ACCESS_SHARE` for the share link, so changing what a link may do is a
firmware change. The share link's on/off switch is the `device.share`
setting, saved with the other settings.

### Access bits

The bits are independent permissions, not levels. They're in
`bitbang_access.h`:

| Bit | Name | Guards | Share |
|---|---|---|---|
| 0 | `BB_ACCESS_APP` | the app's pages and HTTP, through the bridge | yes |
| 1 | `BB_ACCESS_SETTINGS_READ` | the settings page: values that aren't secret | yes |
| 2 | `BB_ACCESS_SETTINGS` | changing rows marked `.guest` | yes |
| 3 | `BB_ACCESS_CONSOLE` | reading the console | |
| 4 | `BB_ACCESS_CONSOLE_INPUT` | typing into the console | |
| 5 | `BB_ACCESS_RESTART` | restarting the device | |
| 6 | `BB_ACCESS_OTA` | firmware upload | |
| 7 | `BB_ACCESS_WIFI` | the Wi-Fi rows, and applying them | |
| 8 | `BB_ACCESS_BACKUP` | settings export and import | |
| 9 | `BB_ACCESS_CODES` | who gets in: the share link and the PIN | |
| 11 | `BB_ACCESS_SETTINGS_ADMIN` | changing every row not marked `.guest` | |
| 16 | `BB_ACCESS_CAMERA` | reserved for the camera's streams; nothing checks it yet | yes |
| 17 | `BB_ACCESS_IO` | reserved for driving pins; nothing checks it yet | yes |

Bits 0 to 15 are bitBang's core, 16 to 31 its modules (the share link holds
all of them), and 32 to 63 the app's own. The owner holds every bit; the
share link holds none of the app's. So an app that guards a settings row with
one of its bits, in the row's `access` or `see` ([settings.md](settings.md)),
makes that row the owner's alone.

### Getting the links

On the serial port: with `cfg.print_url` (on by default), bitBang prints both
links in a box each time the device registers with the signaling server. With
`cfg.print_qr`, the first registration after boot also prints the owner link
as a QR code. Neither goes into the console's backlog, where a remote session
could read it.

In code, `bitbang.h` has:

```c
size_t      bitbang_url(char *buf, size_t cap);        /* share link */
size_t      bitbang_owner_url(char *buf, size_t cap);  /* owner link */
uint8_t    *bitbang_qr(int *size);                     /* share link's QR code */
uint8_t    *bitbang_qr_encode(const char *text, int *size);   /* any text's */
const char *bitbang_uid(void);
const char *bitbang_share_code(void);                  /* share code */
int         bitbang_connections(void);                 /* browsers connected now */
```

These functions work once `bitbang_init` has returned. `bitbang_url` and
`bitbang_owner_url` write the link into `buf` and return its length the way
`snprintf` does; before `bitbang_init`, they write an empty string.
`bitbang_url` also writes an empty string while the owner has the share link
switched off.

`bitbang_qr` returns the share link's QR code as `*size` by `*size` bytes,
row by row, 1 for a dark module and 0 for a light one. For a bitBang link,
`*size` is 33. The bytes come from PSRAM when there is some, and the caller
frees them. It returns NULL before `bitbang_init` or on failure, and is safe
to call from any task. When drawing it, leave a light margin four modules
wide around it, which phones need to read it:

```c
int n;
uint8_t *qr = bitbang_qr(&n);
if (qr != NULL) {
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (qr[y * n + x]) draw_square(x, y);
    free(qr);
}
```

`bitbang_qr_encode` does the same for any text up to about 270 bytes, such
as a Wi-Fi QR code that joins the setup access point
(`WIFI:T:nopass;S:<ssid>;;`). Unlike the other functions here, it works
before `bitbang_init` returns, so `cfg.on_net` can call it while the access
point is open.

`bitbang_connections` returns how many browsers are connected right now, on
either link, counting each from when it gets through until it leaves. The
camera example shows it on its screen.
