# bitBang for ESP32: what it costs in flash, memory and CPU

How much bigger bitBang makes a program, how much more RAM it uses, and how
much CPU it takes while idle, with the numbers broken down by connected
client, and what that buys. Measured on an ESP32-S3 by
building the same program twice: once as ESP-IDF ships it, and once with
bitBang added.

## In short

| | What bitBang adds |
|---|---|
| Flash (the app image) | about 890 KB |
| Internal RAM, no clients | about 80 KB less free |
| Internal RAM, per connected client | about 6 KB |
| PSRAM, no clients | about 0.4 MB |
| PSRAM, per connected client | about 240 KB |
| PSRAM, briefly while a client connects | about 0.8 MB more |
| CPU, no clients | about 0.2% of one core |
| CPU, per idle client | about 1% of one core |

BitBang needs PSRAM. Most of its working memory is there, which keeps
internal RAM for what has to be internal: task stacks that write flash, DMA
buffers, and Wi-Fi's own.

These are early numbers. BitBang's ESP32 port is fairly new, and there's
plenty left to trim. Each client's PSRAM has already been halved once, from
about 470 KB. The 0.8 MB a connecting client briefly takes is one oversized
structure ([issue #1](https://github.com/richlegrand/bitbang-esp32/issues/1)),
for example, and about 145 KB of the flash is strings, mostly log messages.
Expect these numbers to shrink.

## Is it worth it?

The answer is different for a device you reach only on its own network and
for one you reach from anywhere.

**For local access only, it depends.** ESP-IDF's own web server already
serves pages on the local network, at a fraction of the flash and RAM and
with no PSRAM. What bitBang adds is what you would otherwise write around
that server:

- **A console.** If your device is somewhere on your local network with
  only Wi-Fi, no USB, debugging it is difficult without one. BitBang's
  console shows the device's log in a browser tab, from early in the boot,
  and can take typed input. After a crash, the next boot keeps the crashed
  boot's last output and saves it, so you can read why it crashed, even after
  a power cycle. See [console.md](console.md).
- **A settings page.** Declare a table of values in C and the browser
  renders a page to view and change them, with persistence in NVS and a
  Restart for the ones that apply at the next boot. See
  [settings.md](settings.md).
- **Firmware updates from the browser,** with rollback to the previous image
  if the new one doesn't prove itself. See [ota.md](ota.md).
- **A browser runtime that keeps the page connected.** When the device
  restarts, the page says so, reloads itself, and picks up once the device is
  back. When the network drops for a moment, it reconnects under the page you
  are looking at instead of failing. And it checks that the device is the one
  the URL names, by its key, before trusting it.
- **Wi-Fi handling** that makes sure the device is never left unreachable,
  with a captive portal for picking a network, a fallback when a new one
  doesn't work, and so on. See [api.md](api.md#wi-fi).
- **An `https://` address** with a valid certificate. A page from
  `http://192.168.x.x` is not a secure context, and browsers withhold some
  features from it: WebCodecs, for one, which a page needs to decode an H.264
  stream itself.

**For remote access, it does what usually takes an IoT platform.** Reaching
a device from anywhere usually means an account with a cloud service,
credentials provisioned onto each device, and a broker that every message
passes through. BitBang covers the same ground with no account:

- **Reaching the device.** The device connects out to the signaling server,
  so there is no port forwarding, dynamic DNS or VPN, and nothing on the
  device's network listens for connections from outside.
- **Deciding who gets in.** The access code in the URL lets a browser in, and
  the device can require a PIN as well. The device checks both itself; no
  account on someone else's server decides.
- **A direct connection.** Once the signaling server has introduced them,
  the browser and the device talk to each other over WebRTC. Usually the
  path between them is direct. When the networks in between don't allow
  that, a relay server forwards the traffic.
- **Everything above, from anywhere.** The console, the settings page and
  firmware updates work the same from the other side of the world, so a
  device in the field can be debugged, reconfigured and updated without a
  visit.

With no cloud service in the middle, nothing makes a round trip through a data
center, and the connection is encrypted end to end; a relay, when one is
needed, forwards only encrypted traffic. What it still depends on is the
signaling server: while that is unreachable, a browser can't make a new
connection to the device.

## How this was measured

The program is ESP-IDF's file server example
(`examples/protocols/http_server/file_serving`), built twice for the
ESP32-S3:

- **Stock:** the example as ESP-IDF ships it.
- **BitBang:** `examples/file_server` in this repo, which is the same example
  with bitBang added, built from this repository's source.

Both builds use exactly the same ESP-IDF settings: `sdkconfig.bitbang` and
`sdkconfig.bitbang.esp32s3` (240 MHz, `-O2`, a 1 ms tick, 32 KB instruction
and 64 KB data cache, PSRAM allocation), and the same board settings, for an
ESP32-S3-EYE with 8 MB of octal PSRAM. The only setting that differs is the
partition table. So the differences below are bitBang's, not tuning's.
Without the same settings the comparison is skewed: ESP-IDF's default cache
sizes alone change how much internal RAM is left.

The flash numbers include two choices bitBang makes for its own stack:
usrsctp compiled for size, and ESP-IDF's common certificate bundle (see
[Getting flash back](#getting-flash-back)). The RAM and CPU numbers were
measured before those two changes; neither changes RAM or CPU measurably.

ESP-IDF v5.5.5. The device and the browser were on the same network, so each
connection was direct.

## Flash

From `idf.py size`:

| | Stock | bitBang | Added |
|---|---|---|---|
| App image | 758,912 | 1,651,280 | 892,368 (871 KB) |
| Code (`.text`) | 564,064 | 1,197,648 | 633,584 |
| Read-only data (`.rodata`) | 90,304 | 344,872 | 254,568 |

These were measured before crash reports, which add about 17 KB of code (about
890 KB in all) and a 128 KB `coredump` partition, outside the image.

Where the 871 KB goes, from `idf.py size-components` (flash only):

| What | Added | Main parts |
|---|---|---|
| WebRTC transport (the KVS port) | about 415 KB | usrsctp, which carries the data channels, 227 KB; the KVS SDK 137 KB; libsrtp 25 KB |
| bitBang's own components | about 150 KB | including the browser pages they serve: settings, console, streams, updates |
| String literals | about 145 KB | mostly log messages, across the whole stack |
| TLS and crypto | about 110 KB | mbedTLS, with the common CA certificate bundle. The stock server serves plain HTTP on the local network and has no TLS |
| C library | about 45 KB | more of `printf` and its relatives |
| Networking extras | about 40 KB | more of lwIP, the HTTP and WebSocket clients, the QR code |

`idf.py size-components` lists the string literals under `esp_app_format`,
because the linker merges every string into the first input section that has
one. Which section that is can differ between two builds, so the string row is
approximate.

With the two-slot table from the
[setup steps](api.md#adding-bitbang-to-a-project) (1.88 MB slots on 4 MB of
flash, after the core dump partition), this image leaves 16% of a slot, about
310 KB, for the program's own growth.

### Getting flash back

**Already done, about 84 KB.** BitBang makes two choices for its own stack
that cost nothing measurable:

- **usrsctp compiled for size,** about 34 KB. Its CMakeLists sets `-Os` on the
  library whatever the rest of the build uses. Measured on an ESP32-CAM, one
  viewer, two minutes: no less video throughput than at `-O2`.
- **The common certificate bundle,** about 50 KB. ESP-IDF's full bundle has
  about 150 root certificates; the common one has the 40-odd authorities that
  issue nearly every certificate on the web. `bitba.ng`'s chain ends at ISRG
  Root X2, which is in it. A self-hosted signaling server with a certificate
  authority outside it, or an app making its own HTTPS calls to one, sets
  `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y`.

**Your choice, if you need more:**

- **Compile everything for size,** about 130-140 KB more:
  `CONFIG_COMPILER_OPTIMIZATION_SIZE=y` in your `sdkconfig.defaults`. It also
  leaves about 5 KB more internal RAM free. Measured on the camera, one
  viewer: on the S3 it cost nothing (the Wi-Fi link was the limit), on the
  ESP32-CAM about 3% of the video throughput. That cost came from the
  packet path -- lwIP, mbedTLS and the KVS SDK -- not from usrsctp.
- **No console,** about 28 KB, plus 64 KB of PSRAM. With `BITBANG_CONSOLE` off
  (bitBang > Console), the console's code, its page and its buffer all leave
  the build. The serial port still gets the log and the links, and the log
  level control moves to the Device tab. What you give up is reading the log
  in a browser, including the log of a boot that crashed.
- **No crash reports,** about 17 KB of code plus the 128 KB `coredump`
  partition. Two changes: `CONFIG_ESP_COREDUMP_ENABLE_TO_NONE=y`, and a
  partition table without the `coredump` line, with its space given to the app
  slots (0x1F0000 each on 4 MB). Leave the partition out without the first, and
  ESP-IDF logs an error at every boot. A new table needs a USB flash. What you
  give up is the backtrace of a crash; the saved log of the crashed boot stays.

### Why so much flash?

Mostly the WebRTC stack, and none of it is optional. WebRTC isn't one
protocol, it's a stack of them: ICE, STUN and TURN to find a way through the
routers, DTLS for the handshake, SCTP to carry the data channels, SRTP for
media, and SDP to describe it all. A browser won't talk to the device until
every one of them works, so there's no leaving out the parts a program
doesn't think it needs. Add mbedTLS, which both the DTLS handshake and the
connection to the signaling server use, and that's about 525 KB of the
871. The ESP32 and ESP32-S3 are up to the task, with two cores, megabytes of PSRAM, and
hardware for AES, SHA and the big-number math behind RSA, so the encryption
doesn't have to be done the slow way. It's almost as if they were
*designed* for this.

For perspective, in the late '90s I remember thinking 100 KB of extra
firmware was a steep price for putting a TCP/IP stack on a microcontroller.
It was worth it then -- the chip could talk to the internet. This is the same
trade one layer up, and now the chip can talk to a browser, anywhere,
encrypted.
And these days 4 MB of flash comes standard on a board that costs about as
much as a cheeseburger.

## RAM

Each build logs the same line every 10 seconds:

```c
ESP_LOGI(TAG, "heap: internal %u/%u free (low %u) | psram %u/%u free (low %u)",
         (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
         (unsigned) heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
         (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
         (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
         (unsigned) heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
         (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
```

The numbers below come from that line, in bytes: once with no browser
connected, then with one, then with two. "Low" is the least the heap has had
free since boot.

For internal RAM, read that low with care. Internal RAM is several regions,
and `heap_caps_get_minimum_free_size` adds up each region's own lowest point,
reached at different moments, so the sum can sit far below anything the
device went through. On the ESP32-S3-EYE camera it reported about 10 KB where
the real low was about 42 KB. The internal lows and "free minus low" below
come from that sum. `bitbang_log_heap` ([api.md](api.md#utilities)) reports
the largest free internal block instead, the figure that decides whether an
allocation fails.

### Internal RAM

| | Stock | bitBang, 0 clients | 1 client | 2 clients |
|---|---|---|---|---|
| Heap after boot | 341,587 | 307,251 | 307,251 | 307,251 |
| Free | 201,819 | 120,427 | 114,647 | 109,535 |
| Low | 169,492 | 87,832 | 81,140 | 75,940 |
| Free minus low | 32,327 | 32,595 | 33,507 | 33,595 |

### PSRAM

| | Stock | bitBang, 0 clients | 1 client | 2 clients |
|---|---|---|---|---|
| Heap after boot | 8,388,608 | 8,322,736 | 8,322,736 | 8,322,736 |
| Free | 8,301,988 | 7,922,016 | 7,676,356 | 7,451,964 |
| Low | 8,290,424 | 7,910,028 | 6,896,336 | 6,658,880 |
| Free minus low | 11,564 | 11,988 | 780,020 | 793,084 |

The stock server's numbers are the same with clients: it serves one request
at a time from one task, and uploading, downloading and three simultaneous
download loops moved its low mark by under 4 KB.

### What the numbers say

**With no clients**, bitBang leaves 81 KB less internal RAM free. 34 KB of it
is static RAM, which is why the heap starts smaller, and 47 KB is in use:
the signaling connection, bitBang's tasks and their state. PSRAM has 380 KB
less free: 64 KB is the console's buffer, which keeps the log of a boot that
crashed. Most of the rest is the stacks of bitBang's tasks that never write
flash, which it puts in PSRAM on purpose, and the signaling connection's TLS
buffers.

**Each connected client** costs about 6 KB of internal RAM and 220 to 245 KB
of PSRAM: the WebRTC session's ICE, DTLS and SCTP state, its buffers, and the
stacks of the threads it adds. It was about twice that until the KVS port
stopped giving every session an audio path, which a data-only session never
uses, and a 64 KB receive buffer for packets of about 1.2 KB.

**The low marks.** "Free minus low" is the deepest a heap has dipped below
where it runs. At boot that dip is the same in both builds, about 32 KB of
internal RAM and 12 KB of PSRAM: ESP-IDF's Wi-Fi driver, while it associates.
BitBang adds no dip of its own while idle; the identity, the signaling
server's TLS handshake and registration don't deepen it.

The one dip bitBang adds is in PSRAM, while a client connects: about 0.8 MB
for a moment, above what the connection then keeps. It is the KVS SDK's
parsed SDP, a fixed 846 KB structure sized for the worst case, which the SDK
allocates while it writes the offer and again while it reads the browser's
answer, and frees each time. Shrinking it is
[issue #1](https://github.com/richlegrand/bitbang-esp32/issues/1).

Internal RAM has no such dip. A connection's setup lowers the internal low
mark by little more than the connection keeps.

## CPU

How busy each core is with the program idle: no requests, and each browser
left connected without doing anything. Both builds were rebuilt with FreeRTOS
run-time statistics (`CONFIG_FREERTOS_USE_TRACE_FACILITY` and
`CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`) and a task that, every 10 seconds,
reads `uxTaskGetSystemState` and logs how much of the window each core spent
outside its idle task. The ranges are across several windows.

| | Stock core 0 | Stock core 1 | bitBang core 0 | bitBang core 1 |
|---|---|---|---|---|
| 0 clients | 0.4 to 0.5% | 0.0% | 0.6% | 0.0% |
| 1 client | 0.4 to 0.5% | 0.0 to 0.1% | 1.6 to 1.8% | 0.1 to 0.2% |
| 2 clients | 0.4 to 0.5% | 0.0% | 2.3 to 2.5% | 0.2 to 0.3% |

With no clients the two are about the same: Wi-Fi, lwIP and the system
timers, with bitBang's signaling connection adding a fraction of a percent.

Each idle client costs bitBang about 1% of one core, spread over the 3 or 4
tasks a session adds, none of which reaches 0.5% on its own. It is what keeps
a WebRTC session alive with nothing to carry: ICE consent checks, SCTP
heartbeats and the SDK's timers. The stock server's tabs cost nothing once
their pages have loaded, since HTTP keeps no session open.

A client connecting costs more for a moment, about 10% of core 0 over the
10 seconds that include it: writing the offer and the DTLS handshake.

At these numbers, idle CPU is not something to plan around: two connected
clients take under 3% of one core, out of two.

## Planning for your board

Internal RAM is the one to watch. On the ESP32-S3-EYE, two clients leave
109 KB free, and 76 KB at the lowest point since boot, before the program
does anything of its own. A program with large internal buffers, such as a
camera's DMA buffer, or many internal task stacks, takes from there.

PSRAM, roughly: 0.4 MB for bitBang, plus 240 KB per client, plus 0.8 MB
while one more is connecting. BitBang serves up to three clients at once by
default (`CONFIG_KVS_MAX_CONCURRENT_STREAMS` is 4: a reconnecting browser
needs a slot before its old session is reclaimed). That comes to about
1.9 MB, which fits a board with 4 MB of PSRAM with room to spare, and is
small beside the 8 MB of most ESP32-S3 boards.

Media streams use more. A camera's frames, and the buffers that carry them,
are on top of these numbers; see [streams.md](streams.md).

## Measuring your own program

- Call `bitbang_log_heap` every few seconds, as `examples/hello` does, and
  read its line with no clients, then with each client you expect. It
  reports internal RAM's largest free block rather than the summed low
  described under [RAM](#ram) ([api.md](api.md#utilities)).
- For a breakdown, set `CONFIG_BITBANG_MEMORY_REPORT=y`
  ([configuration.md](configuration.md#diagnostics)). Every minute it logs each
  heap, every task's stack size and its peak, and the largest internal blocks.
- `idf.py size` and `idf.py size-components` give the flash and static RAM.
- For CPU, turn on the two FreeRTOS options above and compare the idle tasks'
  run-time counters (`IDLE0` and `IDLE1`) across a window with what the
  window lasted.

These numbers are from the ESP32-S3. The original ESP32 has less internal
RAM, and its numbers have not been measured the same way.
