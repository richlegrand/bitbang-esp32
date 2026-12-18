# The bitBang API

How to start bitBang, configure it, serve pages, handle Wi-Fi, and give out
the device's links. Settings, the console, streams and updates have guides of
their own: [settings.md](settings.md), [console.md](console.md),
[streams.md](streams.md) and [ota.md](ota.md). Every build option is in
[configuration.md](configuration.md).

## Adding bitBang to a project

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
   updated from the browser, and a core dump partition for crash reports. On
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

These five are the API. A function in them marked "Internal" is for bitBang's
own components, not your code. `bitbang_signaling` and `bitbang_httpd` are
internal too, and `bitbang` brings them in for you.

## Lifecycle

```c
bitbang_init(&cfg);              /* NVS, identity, network */
/* start your server, register streams and settings */
bitbang_start(server);           /* declare channels, connect, serve */
```

Data channels must be in the SDP before the first offer, and streams can only
be registered once the network is up, hence two calls.

### bitbang_init

`esp_err_t bitbang_init(const bitbang_config_t *cfg)`. NULL means
`BITBANG_CONFIG_DEFAULT()`. The struct is copied; its strings are not, so they
must outlive the call.

1. `nvs_flash_init()`. It never erases NVS: `ESP_ERR_NVS_NO_FREE_PAGES` and
   `ESP_ERR_NVS_NEW_VERSION_FOUND` are returned to you. Call
   `bitbang_nvs_init()` first if the app keeps nothing of its own in NVS
   ([Utilities](#utilities)).
2. Load the device identity, or generate an RSA-2048 key on a blank device.
3. With `netif` NULL, bring up Wi-Fi, provisioning if needed
   ([Wi-Fi](#wi-fi)). Otherwise use the network as it is.

Returns once there's an IP address, which on the owned path can take as long
as provisioning does. `ESP_ERR_INVALID_STATE` on a second call;
`ESP_ERR_INVALID_ARG` for an `ap_password` that isn't 8 to 63 characters.

After it returns, start your `esp_http_server`, register streams
([streams.md](streams.md)) and settings ([settings.md](settings.md)). The link
functions work from here on.

### bitbang_start

`esp_err_t bitbang_start(void *local_server)`. `ESP_ERR_INVALID_STATE` before
`bitbang_init`.

1. Declares the control channel and every registered stream. No channels can
   be declared after this.
2. Starts the KVS WebRTC app with data channels only, `kvs_webrtc` logging at
   WARN (unless `BITBANG_KVS_DEBUG_LOG`).
3. Installs the state observer, which prints the links and then calls
   `on_state`.
4. Starts the console (`cfg.console`) and registers the Device tab
   (`cfg.settings`), with its Wi-Fi rows on the owned path.
5. Starts the HTTP bridge ([Serving pages](#serving-pages)).
6. Starts the task that connects to signaling, and returns.

The device is reachable when `on_state` reports `BITBANG_STATE_CONNECTED`.

### The hello example

`examples/hello/main/hello_main.c`, trimmed:

```c
void app_main(void)
{
    ESP_ERROR_CHECK(bitbang_nvs_init());   /* bitbang_init won't erase */

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));

    httpd_handle_t page = page_start();     /* esp_http_server, one handler */
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));
    ESP_ERROR_CHECK(bitbang_start(page));
    /* ... */
}
```

The page links to `/*settings` and `/*console`, bitBang's own pages.

## bitbang_config_t

Start from `BITBANG_CONFIG_DEFAULT()`. A zeroed struct turns off `console`,
`settings`, `bridge`, `print_url` and `print_qr`.

### Network

| Field | Default | Meaning |
|---|---|---|
| `netif` | NULL | NULL: bitBang owns Wi-Fi ([Wi-Fi](#wi-fi)). Otherwise the network is already up (Ethernet, your own Wi-Fi) and bitBang doesn't touch it. |
| `ap_ssid` | NULL | Provisioning access point name. NULL: `bitbang-` and four characters of the UID. |
| `ap_password` | NULL | 8 to 63 characters for WPA2-PSK. NULL or empty: open. |
| `ap_after_ms` | 0 | How long the network can be missing before the access point opens. 0: five minutes. |
| `on_net` | NULL | Network state callback, below. |

The `ap_*` fields and `on_net` apply only when `netif` is NULL. On that path
`bitbang_init` calls `esp_netif_init`, `esp_event_loop_create_default` and
`esp_netif_create_default_wifi_sta` itself, so don't create the default event
loop first.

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
`bitbang_init` and later from Wi-Fi tasks. A board with a display can use
`PROVISIONING` to show the access point.

### Modules

| Field | Default | Meaning |
|---|---|---|
| `console` | true | Start the console. |
| `settings` | true | Register the Device tab. The registry works either way. |
| `bridge` | true | False: requests for your paths get a 404. `/__bitbang/` is still served. |
| `bridge_host`, `bridge_port` | `127.0.0.1`, 80 | Loopback mode only. |

These decide what starts, not what is linked.

### Signaling and callbacks

| Field | Default | Meaning |
|---|---|---|
| `connect_timeout_ms` | 10000 | Signaling WebSocket network timeout. |
| `on_state` | NULL | `void (*)(bitbang_state_t, void *user)`: `DISCONNECTED`, `CONNECTING`, `CONNECTED`. |
| `on_message` | NULL | `void (*)(const char *json, size_t len, void *user)`: each inbound signaling control message. |
| `observer_user` | NULL | `user` for `on_state`, `on_message` and `on_net`. |
| `print_url` | true | Print both links at each registration, to the serial port only. |
| `print_qr` | `CONFIG_BITBANG_URL_QR` | Also print the owner link as a QR code at the first registration after boot. |
| `pin` | NULL | NULL: `CONFIG_BITBANG_PIN`. `""`: none. See [PIN](#pin). |
| `own_acceptance` | false | The app accepts updates itself, rather than bitBang at the first registration. See [ota.md](ota.md#probation-and-acceptance). |

`on_state` and `on_message` are called after the library's own handlers, and
only from `bitbang_start` on. The server host is `CONFIG_BITBANG_SERVER`.

### PIN

A PIN is a second factor on top of the link, the same exchange as the CLI's
`-pin`:

- The device answers `connect` with `auth_required`, and the page asks for
  the PIN. Until it's given, every other message from that session is
  dropped: requests, subscriptions, console input.
- Each wrong PIN is answered after 2 s; the third closes the session.
- The page keeps a PIN that worked in `sessionStorage`, so reconnects and
  reloads resend it. A new tab asks again.
- The device keeps only its SHA-256 and compares in constant time. A PIN
  set in menuconfig is in the image, so set it from an untracked file, at run
  time, or on the Device tab.

The owner can change it on the Device tab (the PIN row), without a rebuild. It
starts as `CONFIG_BITBANG_PIN`, a value set there is saved, and Restore
defaults goes back to the Kconfig one. A change applies to sessions that
connect afterwards; sessions already open aren't asked. When the app sets
`cfg.pin`, that wins and the row is readonly.

One PIN per device; the CLI's per-path PINs aren't supported.

## Utilities

```c
esp_err_t   bitbang_nvs_init(void);
const char *bitbang_build_id(void);
void        bitbang_log_heap(const char *tag);
```

`bitbang_nvs_init` calls `nvs_flash_init()`, and on `ESP_ERR_NVS_NO_FREE_PAGES`
or `ESP_ERR_NVS_NEW_VERSION_FOUND` erases the partition and initializes it
again. For an app that keeps nothing in NVS but bitBang's identity and
settings; call it before `bitbang_init`, which never erases. Erasing loses the
identity, so the device gets a new UID and new links.

`bitbang_build_id` is the first 16 hex digits of the running image's ELF hash.
It changes on every link, unlike the boot banner's compile time, so comparing
it with what `idf.py build` printed confirms the flash took.

`bitbang_log_heap` logs one line at INFO under `tag`: internal RAM free of
total and its largest free block, then PSRAM free of total and its low-water
mark. The internal figure is the largest block, not
`heap_caps_get_minimum_free_size`: that sums each region's own low, which can
be far below anything the device reached.

## Serving pages

| `cfg.bridge` | `local_server` | Mode | Behavior |
|---|---|---|---|
| true | handle | Direct | Requests are injected into that `esp_http_server`, with no socket. |
| true | NULL | Loopback | Requests go over TCP to `bridge_host:bridge_port`. |
| false | either | Reserved only | Only `/__bitbang/` is served. |

`BITBANG_HTTPD_LOOPBACK` forces loopback even with a handle.

**Direct** is the fast path. The server still listens, so the same pages are
reachable on the LAN by IP address. An injected request has no socket, so a
handler that calls `send()` or `recv()` on `httpd_req_to_sockfd()` fails with
`ENOTSOCK`; such an app passes NULL.

**Loopback** works with any HTTP server, at a cost: on an ESP32-S3, about
250 ms per request and a ceiling near 350 KB/s.

**Reserved only** suits a device whose whole interface is the settings or
console page: `cfg.bridge = false` and `bitbang_start(NULL)`.

In direct mode, `bitbang_start` registers a `/favicon.ico` handler that
answers 204. A favicon handler registered before `bitbang_start` wins; to add
one later, `httpd_unregister_uri` it first.

### Your own files, compressed

`bitbang_embed_web` compiles a folder of files into the firmware, the way
bitBang embeds its own pages. Text (HTML, JS, CSS, JSON, SVG) is stored
gzipped, a third of its size or so; a file that gzip doesn't shrink by at
least a tenth (JPEG, PNG, fonts, audio) is stored as it is. In the
component's `CMakeLists.txt`, after `idf_component_register`:

```cmake
bitbang_embed_web(camera DIR web)    # every file under main/web/, subfolders too
```

and in C:

```c
BITBANG_WEB(camera)                  /* declares camera_web_find */

static esp_err_t index_get(httpd_req_t *req)
{
    return bitbang_send_web(req, camera_web_find, "index.html");
}
```

`bitbang_send_web` sends the whole file with its Content-Type, and
`Content-Encoding: gzip` when it is stored gzipped; nothing is decompressed on
the device. Files are named by their path under the folder
(`images/photo.jpg`). A missing one answers 404 and returns
`ESP_ERR_NOT_FOUND`. Headers set before the call, such as `Cache-Control`, go
out with it. Adding a file needs no CMake change; the folder is read again
when it changes. Known types: `.html`, `.js`, `.mjs`, `.css`, `.json`, `.txt`,
`.svg`, `.png`, `.jpg`, `.gif`, `.webp`, `.ico`, `.woff2`, `.mp3`, `.wav`;
anything else stops the build.

`bitbang_send_json(req, o)` sends a cJSON object as the whole response, as
`application/json` with `Cache-Control: no-store`, and deletes it.

### Reserved paths

`/__bitbang/settings`, `/__bitbang/console` and `/__bitbang/ota` are answered
before bridging, in every mode, so don't register handlers under `/__bitbang/`.
In the browser, the pages are `/*settings` and `/*console`.

### Dialogs

Don't use `alert()`, `confirm()` or `prompt()`: the browser titles them with
the device's origin ("2ofot6uywg6xgoeo.bitba.ng says"), and can offer to
suppress them, after which `confirm()` returns false without asking. Use
`BitBang.ask`:

```html
<script src=/__bitbang__/bitbang.js></script>
```

```js
if (await BitBang.ask('Erase every recording?', { yes: 'Erase', danger: true })) {
  /* ... */
}
```

It resolves true for yes, false for no or Esc. `opts.yes` and `opts.no` label
the buttons ("Yes", "Cancel"); `opts.danger` makes yes red and focuses no.
Colors follow the page's `color-scheme`; `--bb-accent` sets the yes button's.

## Wi-Fi

When `cfg.netif` is NULL.

### At boot

`bitbang_init` sets Wi-Fi storage to RAM (bitBang keeps credentials in its own
`bb_wifi` namespace), connects with `WIFI_ALL_CHANNEL_SCAN` and
`WIFI_CONNECT_AP_BY_SIGNAL` (the strongest AP for the SSID, which matters on
mesh networks), turns power save off, and waits up to `ap_after_ms` for an
address.

Two networks can be tried: the stored one (`wifi.ssid` and `wifi.pass` on the
Device tab) and the default (`CONFIG_BITBANG_WIFI_SSID` and `_PASSWORD`).

- Nothing stored: the default.
- Stored, default empty or the same: the stored one.
- Both, different: they alternate every 30 s.

Whichever connects is stored.

### Provisioning

With nothing to try, or nothing connected within `ap_after_ms`, the device
goes to AP+STA and opens an access point (channel 1, up to four clients) with
a captive portal for choosing a network. The portal shows no device link and
grants no access to the device, but anyone in range of an open access point
can give it a network.

The station keeps retrying meanwhile. Provisioning ends when a network chosen
in the portal reaches the signaling server (TCP to port 443) and is stored, or
when the stored or default network comes back.

If the network drops after boot and stays down for `ap_after_ms`, the same
portal opens in its own task, on port 8080, while the app keeps running. With
a server handle given to `bitbang_start`, phones' connectivity checks on that
server are redirected to the portal.

### From the Device tab

Network and Password are staged; "Apply and reconnect" tries them (reporting
`BITBANG_NET_APPLYING`), stores them only if they reach the server, and falls
back otherwise. With nothing staged, Apply drops and rejoins the current
network.

`BITBANG_WIFI_AP_TEST` erases the stored network at every boot and opens the
access point after 30 s, for testing all of this.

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

With `print_url`, each registration prints both links in a box on the serial
port; with `print_qr`, the first after boot also prints the owner link as a
QR code. Neither goes to the console backlog, where a remote session could
read it. In code:

```c
size_t      bitbang_url(char *buf, size_t cap);        /* share link */
size_t      bitbang_owner_url(char *buf, size_t cap);  /* owner link */
uint8_t    *bitbang_qr(int *size);                     /* share link's QR */
uint8_t    *bitbang_qr_encode(const char *text, int *size);   /* any text's */
const char *bitbang_uid(void);
const char *bitbang_share_code(void);                  /* share code */
int         bitbang_connections(void);                 /* browsers connected now */
```

Valid after `bitbang_init`. The URL functions return the length as `snprintf`
does, and write an empty string before init.

`bitbang_qr` returns `size * size` bytes, row by row, 1 for dark (33 for a
bitBang URL), from PSRAM when it can; the caller frees it. NULL before init or
on failure. Safe from any task. Leave a four-module margin.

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

`bitbang_qr_encode` does the same for any text up to about 270 bytes, such as
a Wi-Fi QR code for the setup access point (`WIFI:T:nopass;S:<ssid>;;`), and
works from the start of `bitbang_init`.

`bitbang_connections` counts the browsers connected on either link, from when
each gets through until it leaves. The camera example's screen shows it.
