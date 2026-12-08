# The device console

The console keeps the device's recent output in a ring in PSRAM and serves it
to a browser. A viewer that connects late still sees what was logged before it
arrived, and the ring survives a crash, so the boot after one can show what
led up to it. Firmware can also let viewers type into stdin, which turns the
console into a remote serial terminal.

The component is `bitbang_console`, header `bitbang_console.h`. Its options
are in [configuration.md](configuration.md#console). The log level control on
the console's toolbar is a setting ([settings.md](settings.md)).

Only the owner link can read the console or type into it. A share link gets
403 from its paths, and the panel shows no console for it.

## Turning it on

The console is on by default. `bitbang_start` starts it early, so the backlog
begins near the top of the boot, and returns its error if init fails.

| Switch | Off |
|---|---|
| `CONFIG_BITBANG_CONSOLE` | The console's code, page and ring leave the build: about 28 KB of flash, plus the ring's PSRAM. The log level control moves to the settings page's Device tab. |
| `bitbang_config_t.console = false` | Built in but not started. The flash and the ring stay reserved. |

The ring is a static buffer in `.ext_ram_noinit`, PSRAM that startup doesn't
clear. It costs `CONFIG_BITBANG_CONSOLE_RING_BYTES` (64 KB by default) of
PSRAM and none of the internal heap. The build stops with an error without
`CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY=y`, which `sdkconfig.bitbang`
sets, so list it first in `SDKCONFIG_DEFAULTS`:

```cmake
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
```

`bitbang_console_init` is safe to call twice; the second call does nothing.
You don't normally call it yourself.

## What is captured

Init reopens stdout and stderr onto a VFS device, `/dev/bbconsole`. Every
write goes into the ring and on to `/dev/console`, so the serial port sees
what it did before. Every task follows the redirect, including tasks already
running. stdout stays line buffered and stderr unbuffered.

| Captured | Not captured |
|---|---|
| `ESP_LOGx` (its default output is `vprintf` to stdout) | Anything before init |
| `printf`, `puts`, anything written to stdout or stderr | `ESP_EARLY_LOGx` and output from an ISR (both go to ROM `ets_printf`) |
| Arduino's `log_x`, with `CONFIG_ARDUHAL_ESP_LOG` | Output written straight to a serial driver |
| | An `esp_log_set_vprintf` function that doesn't chain to `vprintf` |
| | Arduino's `Serial.print`, which bypasses stdio |
| | The panic handler's own output (see [backtraces](#backtraces-when-the-project-writes-core-dumps)) |
| | The owner link and QR code bitBang prints, which go to the serial port only |

Once capture works, init logs `capturing into a 65536 byte ring` (tag
`bb_console`) and prints a boot banner into the ring and the serial port:

```
--- boot #44: panic (3 in a row) | app 1.2.0 (a1b2c3d4) ---
```

The banner ends with `| log starts here` when the previous boot's ring wasn't
kept. If init can't open `/dev/console`, it doesn't redirect at all and
returns `ESP_FAIL`.

## The ring buffer

The ring holds bytes, not lines, so a partial line is stored at once. Every
byte has a sequence number, counted from 0 when the ring was last started
fresh; it never wraps in practice.

```c
uint64_t bitbang_console_head(void);   /* total bytes written; the next byte's number */
uint64_t bitbang_console_first(void);  /* oldest sequence still in the ring */
```

The ring survives every reset that keeps the chip powered: a panic, a
watchdog, a CPU lockup or `esp_restart`. The new boot adopts it and appends,
so the backlog runs across the reset. A power-on, brownout or external reset
starts it empty. On the original ESP32, which can't write back single cache
lines, the ring keeps only what the cache had already written to PSRAM when
the chip reset, so the last moments before a crash may be missing.

### Writing bytes yourself

```c
void bitbang_console_write(const void *data, size_t len);
```

Appends raw bytes to the ring without sending them to the serial port. It
never blocks, allocates or logs. A write larger than the ring keeps its last
`RING_BYTES` bytes. Before init it does nothing.

### Reading with a cursor

```c
size_t bitbang_console_read(uint64_t *cursor, void *out, size_t max,
                            uint64_t *dropped);
```

Copies up to `max` bytes from `*cursor` and advances it; 0 means the cursor is
current. If the cursor points at bytes already overwritten, it moves to
`bitbang_console_first()` and the gap goes in `*dropped` (NULL if you don't
care).

```c
static uint64_t cur;
char buf[256];
uint64_t lost;
size_t n;
while ((n = bitbang_console_read(&cur, buf, sizeof(buf), &lost)) > 0) {
    if (lost) { /* report it */ }
    /* use buf[0..n) */
}
```

Don't log from inside such a loop: each line lands in the ring you are
reading.

## Serving it to viewers

Once init succeeds, the device advertises the `console` stream type to
sessions that may read it. Both ways in live under `/__bitbang/`, which bitBang
answers before bridging anything to your server, so they work with
`cfg.bridge = false` too.

### The backlog: GET /__bitbang/console

`BITBANG_CONSOLE_PATH`. Returns the history, oldest first, as
`text/plain; charset=utf-8`, and ends. `?tail=N` caps it at N bytes. The
`X-BitBang-Console-Head` header gives the head sequence at the time of the
request.

### The live stream

A viewer opens a WebSocket on the same path:

```js
new WebSocket('/__bitbang/console?tail=65536')
```

The browser runtime turns this into a stream whose SYN is
`{"type":"console","tail":65536}`, and `bitbang_httpd` hands it to the
console. The SYN picks the starting point:

| Field | |
|---|---|
| `since` | Resume from this sequence. One older than the ring is clamped, and the gap reported. |
| `tail` | Bytes of history a fresh viewer wants, capped at what the ring holds. |
| neither | Everything the ring holds. |

The device replies before sending any data:

```json
{"first_seq":0,"head":5120,"from":0,"input":false,"boot":44,
 "crash":{"boot":41,"reason":"panic","uptime_ms":734120,"in_a_row":1,"seen":false}}
```

| Field | |
|---|---|
| `first_seq` | Oldest byte in the ring when the stream opened. |
| `head` | Head at open. Bytes past it are live. |
| `from` | Where this viewer starts. |
| `input` | Whether this session may type. |
| `boot` | This boot's number. |
| `crash` | The saved crash, without its text. Absent when there is none. |

After that, every DAT frame is one tag byte, then bytes:

| Tag | |
|---|---|
| `0x00` | History, from before the stream opened. |
| `0x01` | Live output. A chunk that crosses into live is tagged live. |
| `0x02` | JSON control. `{"dropped":4096}` means the viewer fell behind and lost that many bytes. |

The pump task, `bb_console`, polls every 100 ms and sends each viewer up to 8
chunks of 1024 bytes per pass. Up to 4 viewers at once; a fifth is refused. A
failed send makes the pump leave that viewer alone for 1 s while output waits
in the ring; 2 s without another failure ends the run, and after 5 s of
failures the device closes the stream with a FIN so a browser still there
reconnects and resumes. When a session ends, its viewers are dropped at once.

## Input from viewers

Input is off until the firmware turns it on, and nothing else turns it on.

```c
esp_err_t bitbang_console_input_enable(void);
bool bitbang_console_input_enabled(void);
```

Remote stdin makes every serial command handler a remote capability. A
handler written for someone at the bench, such as a `reset` that factory
resets, then answers anyone with the owner link. The device logs a warning
when input is enabled.

Call it after `bitbang_start` and before anything reads stdin. Without a
running console it returns `ESP_ERR_INVALID_STATE`. It:

- creates a 512-byte input queue,
- reopens stdin onto `/dev/bbconsole`, unbuffered,
- feeds the same queue from the local serial port (task `bb_con_in`), so the
  bench and the browser type into the same line. If that task can't start,
  only viewers can type, and a warning says so.

A read of stdin blocks for the first byte, then returns whatever else is
waiting. A non-blocking descriptor returns `EAGAIN` when the queue is empty.
With `CONFIG_BITBANG_SERIAL_SETUP` on, serial lines starting with `bb>` go to
bitBang's setup protocol and never reach stdin.

A viewer's keystrokes arrive as DAT frames on its console stream whose first
byte is `0x00`, the same framing as a shell stream. With input off, they are
dropped. Bytes that don't fit in the queue are lost. The serial console's line
ending translation applies to them too: with
`CONFIG_LIBC_STDIN_LINE_ENDING_CR` a CR becomes LF, and with
`CONFIG_LIBC_STDIN_LINE_ENDING_CRLF` a CR is dropped. Browsers send CR for
Enter.

### Answering the terminal

linenoise in full mode measures the terminal at the start of every line
(`ESC[6n`, `ESC[999C`, `ESC[6n`, `ESC[nD`) and blocks for each answer. No
single terminal can answer for many viewers and a serial monitor, so once
input is enabled the device removes these sequences from the output and
answers `ESC[6n` itself, at the front of the input queue: `ESC[1;256R` inside
the width probe (`ESC[999C` to `ESC[nD`) and `ESC[1;1R` otherwise. The width
is always 256 columns. Other escape sequences pass through.

## The crash after a reset

On the boot after a panic, a watchdog or a CPU lockup, the console adopts the
ring and copies its last `CONFIG_BITBANG_CONSOLE_CRASH_BYTES` (8 KB by
default) to NVS, namespace `bb_crash`, where it outlives a power cycle.

- **One slot.** A new crash replaces the saved one. A crash loop keeps the
  latest, with how many abnormal resets came in a row.
- **Written only after an abnormal reset**, so an ordinary boot can't
  overwrite the crash. `esp_restart` doesn't count as one.
- **Boots are numbered** by a counter in NVS, so a crash reads as "boot #41,
  3 boots ago". With the console off, nothing is written.
- **On the serial port**, the boot after the crash prints the whole excerpt
  once, between `--- crash in boot #N (reason, M min up) | app V (elf) ---`
  and `--- end of crash ---`. Later boots log a warning, until someone marks
  it seen.

Over HTTP, `GET /__bitbang/console/crash` (`BITBANG_CONSOLE_CRASH_PATH`)
returns the saved crash, or 404 when there is none. Zero bytes in the text
come back as `?`.

```json
{"boot": 41, "this_boot": 44, "reason": "panic", "uptime_ms": 734120,
 "in_a_row": 1, "seen": false, "app": "1.2.0", "elf": "a1b2c3d4",
 "text": "..."}
```

`uptime_ms` comes from the last log line's timestamp, and is 0 when there is
none. `POST {"seen":true}` marks it seen, which stops the boot warning and the
panel's offer. The text stays until the next crash replaces it.

From C:

```c
bitbang_console_crash_t c;
if (bitbang_console_crash(&c) && !c.seen) {
    size_t len;
    char *text = bitbang_console_crash_text(&len);  /* malloc'd; free it */
    ...
    free(text);
    bitbang_console_crash_seen();
}
```

`bitbang_console_crash_t` has `boot`, `reason` (an `esp_reset_reason_t`),
`uptime_ms`, `in_a_row`, `seen`, `app` (the version) and `elf` (the first 8
hex digits of its ELF SHA-256). `bitbang_console_boot()` returns this boot's
number (0 with the console off), and `bitbang_console_reason_name()` names a
reset reason ("panic", "task watchdog", ...).

### Backtraces, when the project writes core dumps

The panic handler prints the reason, registers and backtrace straight to the
UART, so they aren't in the ring. `sdkconfig.bitbang` writes core dumps to
flash (`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`, ELF format), and bitBang's
partition tables have a 128 KB `coredump` partition. With both, on an Xtensa
chip, the boot after a panic or watchdog reads the dump's summary and appends
it to the crashed boot's output before saving the excerpt:

```
--- core dump: abort() was called at PC 0x4200eac9 on core 1 | task repl | PC 0x403805d1 ---
EXCCAUSE 0x00000000 (IllegalInstruction)  EXCVADDR 0x00000000
A0  0x...  A1  0x...  A2  0x...  A3  0x...      (A0 to A15, then EPCn)
Backtrace: 0x403805d1 0x4038059d 0x403877a2 0x4200eac9 0x4204146b 0x4200ea3d 0x40381035
```

The registers are the crashed task's. EXCCAUSE means something only after an
exception; after an `abort()` or a failed assert, trust the reason on the
first line.

`idf.py monitor` decodes the addresses as it prints them. Elsewhere, use
`xtensa-esp32s3-elf-addr2line -pfiaC -e build/<app>.elf` with the crashed
image, which the excerpt's banner names by ELF SHA.

A dump already attached to an earlier crash, or from another image, isn't
attached; a line says so instead. The dump stays in flash for
`idf.py coredump-info`. A project with its own partition table needs a
`coredump` partition of its own; without one, ESP-IDF logs an error at boot
and saves no dumps.

## Walkthrough: examples/repl

The REPL example is an `esp_console` command line reachable from the bench
and a browser at once. Almost all of it is stock ESP-IDF; bitBang sits
underneath stdin and stdout.

### The startup order

```c
ESP_ERROR_CHECK(bitbang_init(&cfg));
httpd_handle_t page = page_server_start();
bitbang_settings_log_pin("bitbang_httpd", ESP_LOG_WARN);   /* and four more */
ESP_ERROR_CHECK(bitbang_start(page));   /* the console starts capturing here */
ESP_ERROR_CHECK(bitbang_console_input_enable());
ESP_ERROR_CHECK(esp_console_init(&console_cfg));
register_commands();
xTaskCreate(repl_task, "repl", 4096, NULL, tskIDLE_PRIORITY + 2, NULL);
```

### Keeping it quiet

Log lines print into the line being typed, so the example keeps them out:

- Log pins hold noisy tags at WARN, such as the per-frame INFO lines (one per
  keystroke) and the transport's periodic health reports. A pin holds when
  someone raises the log level later
  ([settings.md](settings.md#log-level-and-log-pins)).
- `sdkconfig.defaults` sets `CONFIG_LOG_DEFAULT_LEVEL_ERROR=y` and
  `CONFIG_LOG_MAXIMUM_LEVEL_INFO=y`, and the `log` command raises the level
  at run time. It's a build default rather than a setting written at startup,
  because a written setting is saved to flash and carries over to the next
  firmware flashed on the board.

### The loop

`repl_task` is a plain linenoise loop in full mode (history, line editing,
tab completion) that calls `esp_console_run`, and the console answers its
width probe ([above](#answering-the-terminal)). It doesn't use
`esp_console_new_repl_usb_serial_jtag`: that constructor probes the terminal
with a short timeout, the bench terminal's late reply lands in the queue as
typing, and it installs a serial driver the example doesn't need.

### Commands

`help`, `free`, `uptime`, `version`, `log`, `url`, `echo`, `restart` and
`crash`. Add your own with `esp_console_cmd_register`.

- `log` reads and writes the `console.log_level` setting rather than calling
  `esp_log_level_set`, so pinned tags stay pinned.
- `url` prints the share link. The owner link never goes into the console's
  log.
- `crash` prints the saved crash, and `crash seen` dismisses it.
- `BITBANG_REPL_TEST_COMMANDS` (menu "bitBang REPL") adds `panic`, which calls
  `abort()`, for testing crash saving. Never ship it: anyone with the owner
  link could crash the device.

### The page

The example serves one page at `/`, the console filling the window:

```html
<div id=con data-bitbang-page=console data-bitbang-keys=page data-bitbang-toolbar=none></div>
<script src=/__bitbang__/bitbang.js></script>
```

## The browser side

### Embedding the panel in your page

```html
<div data-bitbang-page="console"></div>
<script src="/__bitbang__/bitbang.js"></script>
```

`bitbang.js` loads `console-panel.js`, which mounts into a shadow root on the
element. Embedded, the log is 18rem tall unless you set a height on the
element.

| Attribute | |
|---|---|
| `data-bitbang-collapsible` | A toggle that folds the console down to the toggle. Folded, the panel closes its stream; unfolding resumes where it left off. |
| `data-bitbang-drawer` | Instead, a drawer up from the bottom, 18rem tall (full height on a phone), opened by a `<button data-bitbang-open="console">`. An empty button gets a terminal icon; a page without one gets one in the bottom right corner. A pin docks it at the bottom of the page, remembered per page by the browser. Closed, it closes its stream. |
| `data-bitbang-keys="page"` | Keys typed anywhere on the page go to the device, except keys aimed at a field, button or link. Without it, click the log, then type. |
| `data-bitbang-toolbar="none"` | No toolbar. The connection state shows in a corner only while it isn't "connected". |

Style the panel with its CSS custom properties, such as `--accent`, `--dim`,
`--line`, `--bad` and `--ok`, which cross the shadow boundary. The REPL page
sets them on its element.

### The standalone page

Every device with the console built in serves a console page that needs no
HTML of yours. The device serves it, and `console-panel.js`, from files
embedded in the firmware, so they always match the running build:

```
https://<server>/<uid>#<code>/*console
```

From a page the device serves, a relative link to `/*console` reaches it.

### What the panel does

- Opens `/__bitbang/console?tail=65536` the first time and `?since=<seq>` on
  each reconnect, so a reconnect resumes instead of replaying.
- Reconnects with backoff, from 1 s up to 15 s.
- Shows `[N bytes older than the buffer are gone]` when `first_seq` is past
  `from`, and `[N bytes dropped -- viewer fell behind]` on a `dropped`
  control.
- Colors lines by the IDF level letter (`E`, `W`, `I`, `D`, `V`), as
  `idf.py monitor` does, so `CONFIG_LOG_COLORS` isn't needed. ANSI colors,
  when present, win.
- Handles the escapes linenoise uses on the current line and ignores moves
  between lines.
- Offers a cursor only when the SYN reply says `"input": true`. Keys and
  pastes go out as `0x00` frames of at most 1024 bytes: Enter as CR,
  Backspace as Ctrl-H, Ctrl-letter as its control character, and the arrows,
  Home, End and Delete as their escape sequences. Ctrl-C with text selected
  copies instead.
- When the SYN reply reports a crash nobody has dismissed, shows a strip
  under the toolbar ("Crash in boot #41, 3 boots ago: panic after 12.2 min")
  with Show, Download and Dismiss. Dismiss marks it seen on the device. The
  excerpt is rendered with the REPL's line editing applied, so a typed command
  reads as one line; the endpoint keeps the raw bytes.
- Shows settings declared for the console panel, such as the log level, in
  its toolbar ([settings.md](settings.md)).
