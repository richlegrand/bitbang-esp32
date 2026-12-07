# bitBang for ESP32: the core API

This guide covers adding bitBang to an ESP-IDF project, starting it, and
configuring it. It targets ESP-IDF v5.5 and mainly the ESP32-S3.

Related guides:

- [streams.md](streams.md): data channels of your own (`bitbang_stream_register`).
- [settings.md](settings.md): the settings page and `bitbang_settings_register`.
- [console.md](console.md): the device log in a browser.
- [ota.md](ota.md): firmware updates over bitBang.

## What bitBang does

bitBang makes an ESP32 reachable from a browser anywhere, at
`https://<server>/<uid>#<access code>`. The browser and the device talk over
WebRTC data channels, set up through the bitBang signaling server. Your
firmware keeps an ordinary `esp_http_server`, and bitBang carries browser
requests to it, along with a built-in settings page and console.

## Adding bitBang to a project

### The top-level CMakeLists.txt

Include `bitbang.cmake` before `project.cmake`. Then list
`BITBANG_SDKCONFIG_DEFAULTS` first in `SDKCONFIG_DEFAULTS`, so your own files
override it. This is `examples/hello/CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.16)

include("${CMAKE_CURRENT_SOURCE_DIR}/../../bitbang.cmake")

set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.local")
    list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.defaults.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(hello)
```

In your own project, replace `../../` with the path to your bitbang-esp32
checkout. The examples keep Wi-Fi credentials in an untracked
`sdkconfig.defaults.local`, appended last. The camera example
(`examples/camera/CMakeLists.txt`) uses the same pattern and also
layers board files from `boards/` between `sdkconfig.defaults` and the local
file.

### What bitbang.cmake does

- Sets `BITBANG_ROOT` to the bitbang-esp32 directory.
- Finds the KVS WebRTC ESP port. By default it is the submodule at
  `third_party/kvs-webrtc-esp/esp_port`. Set the `KVS_ESP_PORT` environment
  variable to use another checkout's `esp_port` directory.
- Stops with a fatal error if the port is missing. In bitbang-esp32, run
  `git submodule update --init --recursive`.
- Appends to `EXTRA_COMPONENT_DIRS`: bitBang's `components/` directory, and
  only three KVS components, `app_webrtc`, `kvs_webrtc` and `kvs_utils`.
- Sets `BITBANG_SDKCONFIG_DEFAULTS` to `sdkconfig.bitbang`.

The submodule comes with a recursive clone:

    git clone --recursive https://github.com/richlegrand/bitbang-esp32.git

### The bitBang components

`components/` holds these components:

| Component | What it is |
|---|---|
| `bitbang` | `bitbang.h`: init, start, the URL, owned Wi-Fi, the provisioning portal |
| `bitbang_signaling` | Signaling client, device identity, protocol state |
| `bitbang_httpd` | The bridge from data channels to your HTTP server; answers `/__bitbang/` |
| `bitbang_stream` | Data channels of your own (see [streams.md](streams.md)) |
| `bitbang_settings` | The settings registry and page (see [settings.md](settings.md)) |
| `bitbang_console` | The log backlog and console page (see [console.md](console.md)) |
| `bitbang_ota` | Firmware updates (see [ota.md](ota.md)) |

### The public headers

Five headers are the API:

- `bitbang.h`
- `bitbang_settings.h`
- `bitbang_stream.h`
- `bitbang_console.h`
- `bitbang_ota.h`

The rest (`bitbang_signaling.h`, `bitbang_protocol.h`, `bitbang_verify.h`,
`bitbang_identity.h`, `bitbang_httpd.h` and `bitbang_httpd_direct.h`) are
internal to bitBang's components and may change in any release. Include only
the five. A few functions in the five are internal too; their header comments
say "Internal", and a sketch does not call them.

The `bitbang` component requires all of the others, so your `main` component
needs only `bitbang`, plus `bitbang_settings` if it includes
`bitbang_settings.h`. From `examples/hello/main/CMakeLists.txt`:

```cmake
idf_component_register(
    SRCS "hello_main.c"
    INCLUDE_DIRS "."
    REQUIRES bitbang bitbang_settings esp_http_server esp_driver_gpio
             nvs_flash esp_app_format
)
```

The `bitbang` component also pulls `espressif/qrcode` from the component
registry, for the QR code.

### sdkconfig.bitbang and sdkconfig.bitbang.esp32s3

`sdkconfig.bitbang` holds the settings bitBang needs, plus measured tuning.

Required:

- `CONFIG_SPIRAM=y`, with `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=0`.
- The certificate bundle (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y`) for `wss://`.
- mbedTLS DTLS and DTLS-SRTP, ALPN, external memory allocation, and
  asymmetric content length.
- `CONFIG_ENABLE_DATA_CHANNEL=y`.
- `CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192`, since `bitbang_init` runs from
  `app_main`.
- `CONFIG_KVS_MAX_CONCURRENT_STREAMS=4` (three clients; a reconnecting
  browser needs a spare slot).
- `CONFIG_LWIP_MAX_SOCKETS=24`.

Tuning: 240 MHz CPU, `-O2` with assertions off, a 1000 Hz FreeRTOS tick,
hardware AES without the interrupt, a UDP receive mailbox of 32, and Wi-Fi
and lwIP buffers allowed in PSRAM.

ESP-IDF reads `sdkconfig.bitbang.esp32s3` on its own when the target is
`esp32s3`. It sets a 32 KB instruction cache and a 64 KB data cache.

Several required settings are also checked at compile time
(`components/bitbang_signaling/src/config_check.c`). A build missing one
stops with an `#error` that names it. After fixing the defaults, delete the
generated `sdkconfig` so they are read again.

### What stays yours

The board settings belong to the project, not to `sdkconfig.bitbang`: target,
flash size, flash mode, PSRAM mode and speed, console port, and partition
table. The hello example pins `CONFIG_IDF_TARGET="esp32s3"` in its
`sdkconfig.defaults`.

Updates need two app slots and bootloader rollback; see [ota.md](ota.md).
`partitions/` has `ota_8mb.csv` and `ota_4mb.csv`.

## The lifecycle: bitbang_init, then bitbang_start

A bitBang sketch makes two calls:

```c
bitbang_init(&cfg);              // NVS, identity, network
/* start your server, register streams and settings */
bitbang_start(server_handle);    // declare channels, connect, serve
```

The split exists because a data channel reaches the SDP only before the first
offer is generated. Streams must be registered after the network is up and
before signaling connects. The gap between the two calls is that window.

### bitbang_init(const bitbang_config_t *cfg)

`cfg` NULL means `BITBANG_CONFIG_DEFAULT()`. The config is copied, but string
fields are kept as pointers, so pass strings that outlive the call (literals
or statics). In order, it:

1. Returns `ESP_ERR_INVALID_STATE` if called a second time.
2. Fills defaults for a NULL `bridge_host`, a zero `bridge_port` and a zero
   `connect_timeout_ms`.
3. Calls `nvs_flash_init()`. If NVS needs erasing (`ESP_ERR_NVS_NO_FREE_PAGES`
   or `ESP_ERR_NVS_NEW_VERSION_FOUND`), it logs an error and returns that
   code. It never erases NVS. Calling `nvs_flash_init()` yourself first is
   harmless.
4. Loads the device identity, or on a blank device generates an RSA-2048
   keypair and stores it in NVS. On the owned Wi-Fi path the hardware noise
   source is on for this step.
5. On the owned path (`netif` NULL): checks `ap_password` (8 to 63
   characters, or NULL or empty) and returns `ESP_ERR_INVALID_ARG` otherwise.
   Then it brings Wi-Fi up, provisioning if needed. See [Wi-Fi](#wi-fi).
6. With your own `netif`: logs that it is using the network already up, and
   touches nothing else.
7. Logs `uid <uid> -> <server>`.

It returns only once there is an IP address. On the owned path that can take
as long as provisioning takes.

### Between the calls

After `bitbang_init` the network stack is up, so this is where you:

- Start your `esp_http_server` (it needs lwIP).
- Register streams with `bitbang_stream_register` ([streams.md](streams.md)).
- Register settings with `bitbang_settings_register` ([settings.md](settings.md)).

`bitbang_url()`, `bitbang_owner_url()`, `bitbang_qr()`, `bitbang_uid()` and
`bitbang_access_code()` are valid from here on.

### bitbang_start(void *local_server)

Returns `ESP_ERR_INVALID_STATE` before `bitbang_init`. In order, it:

1. Declares the `bitbang` control channel, which pages, settings, the console
   and stream subscribes travel on, then every registered stream
   (`bitbang_stream_declare_all`), and wires the streams' three events: a channel
   opening, a peer leaving, a subscribe message (see
   [streams.md](streams.md)). After this, no more channels can be declared.
2. Pins the `kvs_webrtc` log tag to WARN, unless `BITBANG_KVS_DEBUG_LOG` is
   set.
3. Initializes the KVS WebRTC app with bitBang signaling and data channels
   only (no audio or video capture). With `BITBANG_KVS_DEBUG_LOG`, it then
   raises the KVS log level to DEBUG.
4. Installs its own state observer, which prints the links at registration and
   passes every state change on to your `on_state`, and your `on_message`.
5. Starts the console, if `cfg.console`.
6. Registers the built-in settings, if `cfg.settings`, and on the owned path
   the Wi-Fi settings too.
7. On the owned path, hands `local_server` to the Wi-Fi code, for the portal
   that may open after boot.
8. Starts the HTTP bridge, in a mode chosen from `local_server` and
   `cfg.bridge` (see [Serving pages](#serving-pages)). When it injects into
   `local_server`, it also registers a `/favicon.ico` handler there that
   answers "204 No Content", so a browser's favicon request isn't a 404 on
   every page load. Your own favicon wins if you register it before
   `bitbang_start`, as you would any page. To add one afterwards, call
   `httpd_unregister_uri(server, "/favicon.ico")` first. A
   `<link rel="icon">` in your page needs neither.
9. Starts the WebRTC run task, which connects to signaling.

It returns once that task is created. The device is reachable when
`on_state` reports `BITBANG_STATE_CONNECTED`. At that point the library
prints its links (see [The device's links](#the-devices-links)).

### The hello example

`examples/hello/main/hello_main.c` is the walkthrough. Its `app_main`, trimmed:

```c
void app_main(void)
{
    /* bitbang_init will not erase NVS. This sketch keeps only its identity
     * and the LED there, so it makes that call. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
    cfg.on_state = on_state;
    ESP_ERROR_CHECK(bitbang_init(&cfg));             /* returns with an address */

    httpd_handle_t page = page_start();              /* needs the network */
    ESP_ERROR_CHECK(bitbang_settings_register(SETTINGS,
                                              sizeof SETTINGS / sizeof SETTINGS[0],
                                              BITBANG_SETTINGS_INIT_AS_FOUND));

    /* The handle puts requests straight into the server above. */
    ESP_ERROR_CHECK(bitbang_start(page));

    while (1) {
        heap_report();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
```

Step by step:

1. The sketch erases NVS itself if needed, because `bitbang_init` will not.
2. `bitbang_init` brings up NVS, the identity and Wi-Fi.
3. `page_start` starts an ordinary `esp_http_server` with one handler for `/`.
4. A two-row settings table (an LED switch and free memory) is registered.
5. `bitbang_start(page)` connects. Browser requests are injected into `page`.

Its state callback only logs disconnects:

```c
static void on_state(bitbang_state_t state, void *user)
{
    (void) user;
    if (state == BITBANG_STATE_DISCONNECTED) {
        ESP_LOGW(TAG, "signaling: disconnected");
    }
}
```

The page links to the settings page with a relative `href="/*settings"`. The
browser's service worker serves any path whose first segment starts with `*`
as one of bitBang's pages. The console is at `/*console`.

The camera example follows the same order, with streams registered between
the calls:

```c
ESP_ERROR_CHECK(bitbang_init(&cfg));
ESP_ERROR_CHECK(camera_server_start());
ESP_ERROR_CHECK(camera_server_register_streams());
ESP_ERROR_CHECK(camera_settings_register());
ESP_ERROR_CHECK(bitbang_start(camera_server_handle));
```

## bitbang_config_t

Always start from `BITBANG_CONFIG_DEFAULT()` and change fields. A
zero-initialized struct turns off `console`, `settings`, `bridge`,
`print_url` and `print_qr`, since only the bridge host, bridge port and
timeout get defaults filled in by `bitbang_init`.

```c
bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
cfg.on_state   = on_state;
cfg.on_message = on_message;
ESP_ERROR_CHECK(bitbang_init(&cfg));
```

`BITBANG_CONFIG_DEFAULT()` sets:

```c
.netif = NULL,
.want_code = false,
.console = true,
.settings = true,
.led = true,            /* the board's LED on the Device tab */
.bridge = true,
.bridge_host = "127.0.0.1",
.bridge_port = 80,
.connect_timeout_ms = 10000,
.print_url = true,
.print_qr = BITBANG_PRINT_QR_DEFAULT,   /* CONFIG_BITBANG_URL_QR */
```

Fields not listed are zero or NULL.

### Network

| Field | Default | What it does |
|---|---|---|
| `netif` | NULL | NULL: bitBang owns Wi-Fi (see [Wi-Fi](#wi-fi)). Non-NULL: a network is already up and bitBang touches nothing: no `esp_netif_init`, no `esp_wifi_start`, no waiting. Works for Ethernet or your own provisioning. Scan policy is then yours. |
| `ap_ssid` | NULL | Owned path only. The provisioning access point's name. NULL is `bitbang-` plus the first four characters of the uid. |
| `ap_password` | NULL | Owned path only. 8 to 63 characters for WPA2-PSK, or NULL (or empty) for an open access point. Checked in `bitbang_init`. |
| `ap_after_ms` | 0 | Owned path only. How long the network may be missing, at boot or after a drop, before the access point opens. 0 is five minutes. |
| `on_net` | NULL | Owned path only. Called as the network state changes; see below. |

`netif` is a pointer rather than a bool because
`esp_netif_create_default_wifi_sta` makes a singleton. On the owned path,
`bitbang_init` calls `esp_netif_init`, `esp_event_loop_create_default` and
`esp_netif_create_default_wifi_sta` itself, the last two through
`ESP_ERROR_CHECK`. Do not create the default event loop before calling it.

The `on_net` callback:

```c
typedef void (*bitbang_net_cb_t)(bitbang_net_state_t state,
                                 const bitbang_net_info_t *info, void *user);
```

| State | Meaning |
|---|---|
| `BITBANG_NET_CONNECTING` | The station is trying the stored network |
| `BITBANG_NET_CONNECTED` | The station has an address |
| `BITBANG_NET_PROVISIONING` | The access point and portal are up |
| `BITBANG_NET_APPLYING` | Trying a network staged on the settings page |

`info->ap_ssid`, `info->ap_ip` and `info->ap_url` are set while the access
point is up and NULL otherwise. `ap_url` is `http://192.168.4.1/` at boot, or
the same on port 8080 after boot. The callback gets `observer_user`. It may
be called from inside `bitbang_init`, and from Wi-Fi tasks later. A board
with a display can use `PROVISIONING` to show the access point.

### Modules

| Field | Default | What it does |
|---|---|---|
| `console` | true | Start the console in `bitbang_start`. See [console.md](console.md). |
| `settings` | true | Register the built-in settings (and, on the owned path, the Wi-Fi settings) so the page has them. The registry is always live, so `bitbang_settings_set` works either way. See [settings.md](settings.md). |
| `bridge` | true | Whether requests for your own paths go anywhere. False: they get a 404. `/__bitbang/` is still answered. |
| `bridge_host` | `"127.0.0.1"` | Loopback mode only: where your server listens. |
| `bridge_port` | 80 | Loopback mode only: its port. |

These flags decide what starts, not what is linked. The code is linked either
way.

### Signaling

| Field | Default | What it does |
|---|---|---|
| `connect_timeout_ms` | 10000 | Passed to the signaling WebSocket client as its network timeout. 0 means 10000. |
| `want_code` | false | Adds `"want_code": true` to the register message, asking the server for a pairing code. Leave it off: the firmware does not yet answer a connection made by pairing code, so the code would lead nowhere. |

The server host and protocol version are Kconfig settings, not config fields
(see [menuconfig](#menuconfig)).

### Callbacks

| Field | Default | What it does |
|---|---|---|
| `on_state` | NULL | `bitbang_on_state_t`: `void (*)(bitbang_state_t state, void *user)`. Signaling state: `BITBANG_STATE_DISCONNECTED`, `BITBANG_STATE_CONNECTING`, `BITBANG_STATE_CONNECTED`. |
| `on_message` | NULL | `void (*)(const char *json, size_t len, void *user)`. Each inbound signaling control message, as JSON. |
| `on_net` | NULL | Network state on the owned path (see [Network](#network)). |
| `observer_user` | NULL | The `user` argument passed to all three. |

`on_state` and `on_message` observe; they do not replace the library's
handlers. They are called after the library's own. The library's state
observer prints the links on `CONNECTED` and then calls yours. Both are
installed inside `bitbang_start`, so they see nothing from before it.

### The links on the serial port

| Field | Default | What it does |
|---|---|---|
| `print_url` | true | At each registration, print the owner and share links in a box, to the serial port only, so no log level hides it and the console page never shows it. |
| `print_qr` | `CONFIG_BITBANG_URL_QR` (on) | Also print the owner link as a QR code, the first registration after each boot. Drawn for a dark terminal. |

### PIN

| Field | Default | What it does |
|---|---|---|
| `pin` | NULL: `CONFIG_BITBANG_PIN` | A PIN each browser session must give before the device serves it anything. `""` is none. |

The access code in the URL gets a browser to the device; the PIN is a second
factor on top of it, the same exchange as `--pin` in the bitBang CLI and
proxy, so the browser side needs nothing new:

- On `connect` the device answers `auth_required` instead of `ready`, and the
  page shows a PIN box. The right PIN gets `auth_result` and then `ready`.
- A wrong one is answered after a 2 s pause, and the third closes the
  session.
- Until a session has given it, nothing but its `connect` and `auth` control
  messages is heard: HTTP requests, stream subscriptions and console input
  are all dropped, before any of them does any work.
- The page remembers a PIN that worked in that tab's `sessionStorage`, and
  sends it again by itself on a reload or a reconnect, so the device checks
  it every time but the person types it once per tab. A new tab asks again.
- Only its SHA-256 is kept, and it is compared in constant time. It is still
  compiled into the firmware image, so anyone with the image can read it:
  set it in `sdkconfig.defaults.local` (untracked) rather than a tracked
  file, or give it to `pin` at run time.

One PIN for the whole device. The CLI's per-path PINs are not supported.

## Serving pages

Browser requests reach your firmware through the `bitbang_httpd` bridge. The
mode depends on what you pass to `bitbang_start` and on `cfg.bridge`:

| `cfg.bridge` | `local_server` | Mode | Behavior |
|---|---|---|---|
| true | an `httpd_handle_t` | DIRECT | Each request is injected straight into that `esp_http_server`, with no socket |
| true | NULL | LOOPBACK | Each request goes over TCP to `bridge_host:bridge_port` |
| false | NULL | RESERVED_ONLY | Only `/__bitbang/` is answered; everything else gets a 404 |
| false | a handle | RESERVED_ONLY | As above, and a warning says the handle is not used |

`BITBANG_HTTPD_LOOPBACK` in menuconfig forces LOOPBACK even when a handle is
passed, and logs a warning.

### Direct injection

Pass your server's handle. This is the fast path: no Nagle stall and no
loopback ceiling.

```c
httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
cfg.max_uri_handlers = 1;
httpd_handle_t server = NULL;
ESP_ERROR_CHECK(httpd_start(&server, &cfg));
httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
/* ... */
ESP_ERROR_CHECK(bitbang_start(server));
```

The server's listen socket still exists, so the same pages are reachable on
the LAN by IP address. The settings tour example leaves it that way on
purpose, as a way to tell a bitBang problem from a sketch problem.

An injected request has no real socket. A handler that calls `send()` or
`recv()` on `httpd_req_to_sockfd()` fails (the symptom is `ENOTSOCK` on the
first write).

### Loopback

Pass NULL. The bridge opens a TCP connection to `bridge_host:bridge_port`
for each request. Use it for a server that is not `esp_http_server`, or for
handlers that use the socket directly. It is slower: measured on an ESP32-S3,
about 250 ms of stall per request and a ceiling near 350 KB/s.

### No server of your own

A device whose whole interface is the settings or console page sets
`cfg.bridge = false` and passes NULL:

```c
bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();
cfg.bridge = false;
ESP_ERROR_CHECK(bitbang_init(&cfg));
ESP_ERROR_CHECK(bitbang_start(NULL));
```

The settings, console and update paths still work. `cfg.bridge = false` does
not turn them off; use `cfg.console` and `cfg.settings` for that.

### Reserved paths

Everything under `/__bitbang/` belongs to bitBang. The bridge answers these
paths before any bridging, in every mode, so your server cannot shadow them:

| Path | Served by |
|---|---|
| `/__bitbang/settings` | Settings ([settings.md](settings.md)) |
| `/__bitbang/console` | Console ([console.md](console.md)) |
| `/__bitbang/ota` | Updates ([ota.md](ota.md)) |

Do not register handlers under `/__bitbang/`. In the browser, the pages for
these are at `/*settings` and `/*console`.

### Asking the person at the page

Do not use the browser's `alert()`, `confirm()` or `prompt()` in a page
served through bitBang. The browser titles them with the page's origin, which
is the device's own label at bitba.ng ("2ofot6uywg6xgoeo.bitba.ng says"). They
also stop the page's scripts while open, and a browser can offer to suppress
them, after which `confirm()` returns false without asking.

For an error, say it on the page, next to what went wrong. For "are you
sure?", load the bitBang script and ask:

```html
<script src=/__bitbang__/bitbang.js></script>
```

```js
if (await BitBang.ask('Erase every recording?', { yes: 'Erase', danger: true })) {
  /* ... */
}
```

`BitBang.ask(question, opts)` shows a modal `<dialog>` over the page and
resolves `true` for yes, `false` for no or Esc. `opts.yes` and `opts.no` are
the buttons' words ("Yes" and "Cancel" by default; a verb is better than
"Yes"). `opts.danger` makes the yes button red and puts the focus on no. The
colors follow the page's `color-scheme`; set `--bb-accent` for the yes
button's.

## Wi-Fi

This section is the owned path (`cfg.netif` NULL). With your own netif, none
of it applies, and the Wi-Fi settings rows are not registered.

### Connecting at boot

`bitbang_init`:

1. Calls `esp_netif_init`, creates the default event loop and the default
   station and access point netifs, and initializes Wi-Fi.
2. Sets Wi-Fi storage to RAM, so ESP-IDF keeps no copy of credentials in its
   own NVS namespace. bitBang stores them in the `bb_wifi` NVS namespace.
3. Loads the stored network.
4. Starts the station with `WIFI_ALL_CHANNEL_SCAN` and
   `WIFI_CONNECT_AP_BY_SIGNAL`, so it joins the strongest access point for
   the SSID, not the first one found. This matters on mesh networks.
5. Turns Wi-Fi power save off (`WIFI_PS_NONE`).
6. Waits for an address, up to `ap_after_ms` (five minutes by default).

"Connected" at boot means an address. It does not test the server.

### The stored network and the default network

The stored network is the `wifi.ssid` and `wifi.pass` settings on the Device
tab. The default network is `BITBANG_WIFI_SSID` and `BITBANG_WIFI_PASSWORD`
in menuconfig.

- Nothing stored, default set: the station tries the default network.
- Stored, and the default is empty or identical: only the stored one is tried.
- Stored, and the default differs: the two take turns, 30 s each, for the
  whole `ap_after_ms` wait.

Whichever connects is stored. So a board stuck on a network that has gone
away recovers when flashed with the right default network, without erasing
NVS. The examples set the default network in `sdkconfig.defaults.local`:

```
CONFIG_BITBANG_WIFI_SSID="myssid"
CONFIG_BITBANG_WIFI_PASSWORD="mypassword"
```

Leave it empty in a release build. The device then has no network to try and
opens its access point at once.

### Provisioning: access point and captive portal

When there is nothing to try, or nothing has connected within `ap_after_ms`,
the device switches to AP+STA mode and opens an access point:

- Named `ap_ssid`, or `bitbang-` plus four characters of the uid.
- Open, or WPA2-PSK with `ap_password`.
- Channel 1, at most four clients.
- Logs `provisioning: join Wi-Fi "<name>" ... and open <url>`, and reports
  `BITBANG_NET_PROVISIONING` to `on_net`.

A captive portal runs on it: DNS that answers every name with the access
point's address, and a web page for choosing a network. A phone that joins
sees the page. The portal shows no device link and grants no access to the
device. Anyone in range of an open access point can give the device a network.

While the access point is up, the station keeps retrying the stored (and
default) network every 30 s. Provisioning ends when either:

- a network chosen in the portal connects and reaches the signaling server
  (a TCP connection on port 443), and is stored; or
- the stored or default network comes back by itself.

The access point then closes and `bitbang_init` returns with an address.

### After boot

If the network drops after boot and stays gone for `ap_after_ms`, the same
access point and portal open in a task of their own. The sketch keeps
running. Your server holds port 80 by then, so the portal moves to port 8080.
If you passed a server handle to `bitbang_start`, the phone's connectivity
checks are registered on that server and answered with a redirect to the
portal while it is up.

### Changing the network from the settings page

With `cfg.settings` on, the Device tab has a Wi-Fi section: Network,
Password, "Apply and reconnect", and a "Last change" row that appears when an
Apply fails. Writing the network or password only stages it. Apply tries the
staged network, reporting `BITBANG_NET_APPLYING`. It is stored only if it
reaches the server; otherwise the device goes back to the stored one. With
nothing staged, Apply reconnects to the current network: the station drops and
rejoins it, which resets a link that has gone bad without a reboot. See
[settings.md](settings.md) for the page itself.

### Testing provisioning: BITBANG_WIFI_AP_TEST

`BITBANG_WIFI_AP_TEST` (bitBang > Wi-Fi) is for testing only. At every boot
it erases the `bb_wifi` NVS namespace (identity and settings survive) and
uses 30 s in place of `ap_after_ms`. The device tries only the default
network and opens its access point 30 s later. A suggested setup: make the
default network a phone hotspot that is off, watch the access point open,
then turn the hotspot on and watch it close. A device built with this never
keeps a network across a reboot.

## The device's links

A device has two links, both `https://<server>/<uid>#<code>`, where
`<server>` is `CONFIG_BITBANG_SERVER`. The code after `#` is what grants
access, and it decides how much:

- The **owner link** can do anything: settings, the console, restart,
  firmware updates. It's yours. Keep it on the serial port.
- The **share link** uses the device but can't change or maintain it. It's
  the one to hand out, print on a label, or show on the device's screen.

Either one lets in whoever has it, so anything that shows a link or its QR
code is a key.

### On the serial port

With `print_url` on, each registration prints both, in a box:

```
+---------------------------------------------------------------------------------+
|  Owner link (yours, can change anything):  https://bitba.ng/<uid>#<owner code>  |
|  Share link (no admin, hand this out):     https://bitba.ng/<uid>#<share code>  |
+---------------------------------------------------------------------------------+
```

With `print_qr` on, the first registration after each boot also prints the
owner link as a QR code, drawn for a dark terminal: the one to scan is the
one for whoever is holding the board. Both are written to the serial port
directly: no log level hides them, and they never land in the console page's
backlog, where a remote session could read them. No pairing code is printed.

### From your code

```c
size_t   bitbang_url(char *buf, size_t cap);        /* the share link */
size_t   bitbang_owner_url(char *buf, size_t cap);  /* the owner link */
uint8_t *bitbang_qr(int *size);                     /* the share link's */
const char *bitbang_uid(void);
const char *bitbang_access_code(void);              /* the share code */
```

All five are valid after `bitbang_init`. The device is reachable at its
links only once `on_state` reports `CONNECTED`.

`bitbang_url` writes the share link into `buf` and returns its length as
`snprintf` does, so a short buffer is detectable. Before `bitbang_init` it
writes an empty string and returns 0. `bitbang_owner_url` does the same with
the owner link; think twice before putting that anywhere but the serial port.

```c
char url[160];
if (bitbang_url(url, sizeof url) < sizeof url) {
    show_on_display(url);
}
```

`bitbang_qr` encodes the share link as a QR code and returns a new array of
`size * size` bytes, row by row, 1 for a dark module. The caller frees it.
For a bitBang URL, `size` is 33. It allocates from PSRAM when it can. It
returns NULL with `*size` 0 before `bitbang_init`, if encoding fails, or if
there is no memory. It is safe from any task. Leave a light margin of four
modules (scanners manage with two).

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

`bitbang_uid` and `bitbang_access_code` return the share link's two parts
separately. The owner code comes only inside `bitbang_owner_url`.

## menuconfig

Everything bitBang is in one menu, "bitBang", on menuconfig's top screen.
It is defined in `components/bitbang/Kconfig.projbuild`, which sources the
`Kconfig.in` files of the signaling, console and OTA components.

```
bitBang
  Wi-Fi
  PIN
  Signaling
  Console
  Updates
  [*] Print a QR code of the owner link when it registers
  Diagnostics
```

### Wi-Fi

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_WIFI_SSID` | `""` | The default network, owned path only |
| `BITBANG_WIFI_PASSWORD` | `""` | Its password |
| `BITBANG_WIFI_AP_TEST` | n | Forget the stored network at every boot; access point after 30 s |

### PIN

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_PIN` | `""` | The PIN every browser session must give; empty for none. `bitbang_config_t.pin` wins when set. In the bitBang menu itself, not under Signaling, so it is seen. See [PIN](#pin). |

### Signaling

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_SERVER` | `"bitba.ng"` | Signaling server host, no scheme. The device connects to `wss://<host>/ws/device/<uid>`, and the URL uses it too. |
| `BITBANG_PROTOCOL_VERSION` | 3 | Sent as `"protocol"` when registering. A server whose minimum is higher replies `protocol_too_old`. |

### Console

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_CONSOLE` | y | Capture the log for the console page. Off, nothing is captured. |
| `BITBANG_CONSOLE_RING_BYTES` | 65536 | Backlog size, from PSRAM (4096 to 1048576) |
| `BITBANG_CONSOLE_CRASH_BYTES` | 8192 | How much of a crashed boot's output is saved to NVS (1024 to 16384, and no more than the ring) |

See [console.md](console.md).

### Updates

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_OTA` | n | Firmware updates at `/__bitbang/ota`. Needs two app slots and bootloader rollback. |

See [ota.md](ota.md).

### QR code

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_URL_QR` | y | The default for `bitbang_config_t.print_qr` |

### Diagnostics

| Option | Default | Meaning |
|---|---|---|
| `BITBANG_MEMORY_REPORT` | n | Log where internal RAM went once a minute: the heaps, every task's stack and its peak, the largest internal blocks. With ESP-IDF's standalone heap tracing on too, the call chains behind them. See memory-allocation.md (bitbang-docs). |
| `BITBANG_TEST_WEDGE_AFTER_S` | 0 | Test only: once a session is this old, drop outbound packets over 600 bytes, to check that a session whose data goes unacknowledged is closed and the page reconnects. Never in a shipped build. |
| `BITBANG_KVS_DEBUG_LOG` | n | Raise the KVS SDK's logger to DEBUG and lift the WARN pin on `kvs_webrtc`. The only way to see ICE candidate pairs and checks. Noisy, and it logs from the ICE timer task, so it can change timing. |
| `BITBANG_HTTPD_LOOPBACK` | n | Bridge over loopback even when `bitbang_start` gets a handle. For telling whether a problem is the injection path's. |

The KVS port has its own two menus. Three of their settings matter; see the
"KVS settings" section of the repository `README.md`.

## Boards

The hello example's defaults are for the ESP32-S3-EYE. For another board,
change the target, flash size, PSRAM mode and console port in
`sdkconfig.defaults`.

For camera boards, see `examples/camera/README.md` and the board
files in `examples/camera/boards/`.
