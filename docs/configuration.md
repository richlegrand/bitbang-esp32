# Configuration

bitBang's options are in the "bitBang" menu on menuconfig's top screen.
`sdkconfig.bitbang`, listed first in `SDKCONFIG_DEFAULTS`, sets the ESP-IDF
options bitBang needs and the tuning it was measured with
([below](#sdkconfigbitbang)).

## Wi-Fi

Used only when bitBang owns Wi-Fi (`bitbang_config_t.netif` is NULL). See
[Wi-Fi](api.md#wi-fi).

| Option | Default | |
|---|---|---|
| `BITBANG_WIFI_SSID` | empty | Network to try when none is stored, or the stored one isn't connecting. Whichever connects first is stored. Flashing a board with this set recovers it from a network that's gone, without erasing NVS. |
| `BITBANG_WIFI_PASSWORD` | empty | |
| `BITBANG_WIFI_AP_TEST` | n | Erase the stored network at every boot and open the access point after 30 s instead of `ap_after_ms`. For testing provisioning. |
| `BITBANG_SERIAL_SETUP` | y | Answer `bb> ` commands on the serial port; the web installer uses them to set the network. Turn off if the app reads the serial port without `bitbang_console_input_enable`. |

## LED

Defaults for the Device tab's LED settings (`led.pin`, `led.active_low`),
which the web installer and the Device tab can override.

| Option | Default | |
|---|---|---|
| `BITBANG_LED_GPIO` | -1 | -1 for none. |
| `BITBANG_LED_ACTIVE_LOW` | n | |

## PIN

| Option | Default | |
|---|---|---|
| `BITBANG_PIN` | empty | PIN every browser session must enter, in addition to the link. Three wrong tries close the session. The starting value: the owner can change it on the Device tab, and `bitbang_config_t.pin` overrides both. Stored in the image in plain text. See [PIN](api.md#pin). |

## Signaling

| Option | Default | |
|---|---|---|
| `BITBANG_SERVER` | `bitba.ng` | Signaling server host, no scheme. Also used in the device's links. |
| `BITBANG_PROTOCOL_VERSION` | 3 | Sent at registration. Changing it is for work on bitBang itself. |

## Console

See [console.md](console.md).

| Option | Default | |
|---|---|---|
| `BITBANG_CONSOLE` | y | n removes the console: about 28 KB of flash and the ring's PSRAM. The log level control moves to the Device tab. |
| `BITBANG_CONSOLE_RING_BYTES` | 65536 | Log history, in PSRAM (4 KB to 1 MB). Survives a reset, not a power cycle. |
| `BITBANG_CONSOLE_CRASH_BYTES` | 8192 | Tail of a crashed boot saved to NVS (1 KB to 16 KB, at most the ring size). |

## Updates

See [ota.md](ota.md).

| Option | Default | |
|---|---|---|
| `BITBANG_OTA` | n | Firmware updates from the owner link. Needs two app slots (`partitions/ota_4mb.csv` or `ota_8mb.csv`) and `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`; the build fails without rollback. |

## QR code

| Option | Default | |
|---|---|---|
| `BITBANG_URL_QR` | y | Print the owner link as a QR code at the first registration after boot. Serial only. Default for `bitbang_config_t.print_qr`. |

## Diagnostics

| Option | Default | |
|---|---|---|
| `BITBANG_MEMORY_REPORT` | n | Log heaps, task stacks and their peaks, and the largest internal blocks every minute. With standalone heap tracing on, also the call chains of large allocations. Selects `FREERTOS_USE_TRACE_FACILITY`. |
| `BITBANG_KVS_DEBUG_LOG` | n | KVS SDK logging at DEBUG, including ICE candidate pairs and checks. Noisy, and logs from the ICE timer task. |
| `BITBANG_HTTPD_LOOPBACK` | n | Bridge requests over a loopback socket even when `bitbang_start` gets a server handle. To isolate problems in the direct path. Slower. |
| `BITBANG_TEST_WEDGE_AFTER_S` | 0 | Test only. After this many seconds, drop each session's outbound packets over 600 bytes, to exercise stall detection and reconnection. |

## KVS WebRTC options

The KVS port's menus ("App WebRTC Configuration", "KVS WebRTC Configuration")
have three options that matter to bitBang.

| Option | Default | |
|---|---|---|
| `KVS_MAX_CONCURRENT_STREAMS` | 4 (`sdkconfig.bitbang`) | Sessions at once, 1 to 5. One more than the browsers served, since a reconnecting browser needs a slot before its old session is freed. About 240 KB of PSRAM per browser ([planning](bitbang_resources.md#planning-for-your-board)). |
| `ENABLE_DATA_CHANNEL` | y | Required; the build fails without it. |
| `KVS_TRANSPORT_INSTRUMENTATION` | n | DTLS, ICE and SCTP reports every five seconds. |

## sdkconfig.bitbang

`sdkconfig.bitbang.esp32s3` is read too on an S3. Board settings (flash size,
PSRAM mode, console, partition table) stay in the project.

### Required

Where a missing one would fail quietly, `config_check.c` stops the build.

| Setting | Why |
|---|---|
| `SPIRAM=y`, `SPIRAM_MALLOC_ALWAYSINTERNAL=0` | Buffers in PSRAM. |
| `SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY=y` | The console ring survives a reset. Also makes a board without PSRAM stop at boot. |
| `MBEDTLS_CERTIFICATE_BUNDLE=y`, `ESP_TLS_INSECURE=n` | The signaling connection is verified. |
| `MBEDTLS_SSL_PROTO_DTLS`, `MBEDTLS_SSL_DTLS_SRTP`, `MBEDTLS_SSL_ALPN`, `ESP_TLS_USING_MBEDTLS`, `MBEDTLS_EXTERNAL_MEM_ALLOC`, `MBEDTLS_ASYMMETRIC_CONTENT_LEN` | DTLS and SRTP for WebRTC. |
| `ENABLE_DATA_CHANNEL=y` | Everything bitBang serves is on data channels. |
| `ESP_MAIN_TASK_STACK_SIZE=8192` | `bitbang_init` runs from `app_main`. |
| `LWIP_MAX_SOCKETS=24` | Two UDP sockets per session, plus signaling and DNS. |

### Tuning

| Setting | Value | Trade |
|---|---|---|
| `MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN` | common bundle | About 50 KB less flash than the full bundle. Covers bitba.ng; a server or HTTPS endpoint with a CA outside it needs `..._DEFAULT_FULL`. |
| `COMPILER_OPTIMIZATION_PERF` | `-O2` | `..._SIZE` saves 130-140 KB more flash, for about 3% of throughput on the ESP32 and none measured on the S3 ([getting flash back](bitbang_resources.md#getting-flash-back)). usrsctp is always `-Os`. |
| `COMPILER_OPTIMIZATION_ASSERTIONS_DISABLE` | y | Assertions run through the packet path. |
| `ESP_DEFAULT_CPU_FREQ_MHZ_240` | 240 MHz | Sending is CPU-bound. |
| `FREERTOS_HZ` | 1000 | About 2%, from finer timer resolution. |
| `MBEDTLS_HARDWARE_AES`, no `MBEDTLS_AES_USE_INTERRUPT` | | About 15%. |
| `LWIP_UDP_RECVMBOX_SIZE` | 32 | At the default 6, bursts of inbound packets are dropped, connectivity checks included, which shows up as stalls and disconnects. |
| `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | y | Wi-Fi and lwIP buffers in PSRAM, at no measured cost. |
| `ESP_COREDUMP_ENABLE_TO_FLASH`, `ESP_COREDUMP_DATA_FORMAT_ELF` | y | A crash's core dump goes to the `coredump` partition, and the next boot's console shows its backtrace ([console.md](console.md#backtraces-when-the-project-writes-core-dumps)). Needs that partition, which bitBang's tables have; costs 128 KB of flash. |
| `ESP32S3_INSTRUCTION_CACHE_32KB`, `ESP32S3_DATA_CACHE_64KB` | S3 only | About 5%, for 32 KB of internal RAM. |

The percentages are throughput. The comments in `sdkconfig.bitbang` give the
reasoning and measurements behind each.
