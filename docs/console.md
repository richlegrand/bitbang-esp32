# The device console

The console shows the device's log in a browser, and can take typed input
like a serial terminal. It's a mirror of the device's real console, the serial
port you'd watch with `idf.py monitor`: the same output, line for line, not
reformatted. With input on, what a viewer types goes into the same stdin as
what's typed at the serial port. The few things that go to the serial port
only are listed under [What is captured](#what-is-captured).

Add `/*console` to the owner link to open the console, or put the panel in
your own page ([Embedding the panel](#embedding-the-panel-in-your-page)). It
needs no code: `bitbang_start` starts it. The console keeps the device's
recent output in a ring buffer in PSRAM (the **ring**), so a viewer that
connects late still sees what was logged before it arrived. The ring also
survives a crash, so the next boot can show what led up to it.

The component is `bitbang_console`, header `bitbang_console.h`. Its options
are in [configuration.md](configuration.md#console). The log level control on
the console's toolbar is a setting ([settings.md](settings.md)).

[Only the owner link](api.md#access-bits) can read the console or type into
it: reading needs `BB_ACCESS_CONSOLE`, typing `BB_ACCESS_CONSOLE_INPUT`. A
share link gets 403 from the console's paths, and the panel shows no console
for it.

## Turning it on

The console is on by default. `bitbang_start` starts it early, by calling
`bitbang_console_init()`, so the backlog begins near the top of the boot. If
`bitbang_console_init()` fails, `bitbang_start` returns its error.

| Switch | Effect of turning it off |
|---|---|
| `CONFIG_BITBANG_CONSOLE` | The console's code, page and ring leave the build: about 28 KB of flash, plus the ring's PSRAM. The log level control moves to the settings page's Device tab. |
| `bitbang_config_t.console = false` | Built in but not started. The flash and the ring stay reserved. |

The ring is a static buffer in `.ext_ram_noinit`, PSRAM that startup doesn't
clear. It costs `CONFIG_BITBANG_CONSOLE_RING_BYTES` (64 KB by default) of
PSRAM and none of the internal heap. The build stops with an error without
`CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY=y`, which `sdkconfig.bitbang`
sets, so list it first in `SDKCONFIG_DEFAULTS`
([setup](api.md#adding-bitbang-to-a-project)).

```c
esp_err_t bitbang_console_init(void);
```

`bitbang_console_init` allocates the ring and starts capturing. You don't
normally call it yourself, since `bitbang_start` does. It is safe to call
twice; the second call does nothing.

## Viewing it in a browser

### The standalone page

Every device with the console built in serves a console page that needs no
HTML of yours. The device serves it, and `console-panel.js`, from files
embedded in the firmware, so they always match the running build. Add
`/*console` to the owner link to open it:

```
https://<server>/<uid>#<code>/*console
```

From a page the device serves, a relative link to `/*console` reaches it.

### Embedding the panel in your page

```html
<div data-bitbang-page="console"></div>
<script src="/__bitbang__/bitbang.js"></script>
```

`bitbang.js` loads `console-panel.js`, which mounts into a shadow root on the
element. Embedded, the log is 18rem tall unless you set a height on the
element.

| Attribute | Effect |
|---|---|
| `data-bitbang-collapsible` | A toggle that folds the console down to the toggle. Folded, the panel closes its stream; unfolding resumes where it left off. |
| `data-bitbang-drawer` | Instead, a drawer up from the bottom, 18rem tall (full height on a phone), opened by a `<button data-bitbang-open="console">`. An empty button gets a terminal icon; a page without one gets one in the bottom right corner. A pin docks it at the bottom of the page, remembered per page by the browser. Closed, it closes its stream. |
| `data-bitbang-keys="page"` | Keys typed anywhere on the page go to the device, except keys aimed at a field, button or link. Without it, click the log, then type. |
| `data-bitbang-toolbar="none"` | No toolbar. The connection state shows in a corner only while it isn't "connected". |

Style the panel with its CSS custom properties, such as `--accent`, `--dim`,
`--line`, `--bad` and `--ok`, which cross the shadow boundary. The REPL page
sets them on its element.

### What the panel does

- Resumes where it left off after a reconnect, instead of replaying the
  backlog, and marks any gap: bytes older than the ring, or bytes dropped
  because the viewer fell behind.
- Colors lines by the IDF level letter, as `idf.py monitor` does, so
  `CONFIG_LOG_COLORS` isn't needed.
- Offers a cursor only when input is on ([Input from viewers](#input-from-viewers)).
- When a crash hasn't been dismissed, shows a strip under the toolbar
  ("Crash in boot #41, 3 boots ago: panic after 12.2 min") with Show,
  Download and Dismiss. Dismiss marks it seen on the device.
- Shows settings declared for the console panel, such as the log level, in
  its toolbar ([settings.md](settings.md)).

## What is captured

`bitbang_console_init` reopens stdout and stderr onto a VFS device,
`/dev/bbconsole`. Every
write goes into the ring and on to `/dev/console`, so the serial port sees
what it did before. Every task follows the redirect, including tasks already
running. stdout stays line buffered and stderr unbuffered.

| Captured | Not captured |
|---|---|
| `ESP_LOGx` (its default output is `vprintf` to stdout) | Anything before `bitbang_console_init` |
| `printf`, `puts`, anything written to stdout or stderr | `ESP_EARLY_LOGx` and output from an ISR (both go to ROM `ets_printf`) |
| Arduino's `log_x`, with `CONFIG_ARDUHAL_ESP_LOG` | Output written straight to a serial driver |
| | An `esp_log_set_vprintf` function that doesn't chain to `vprintf` |
| | Arduino's `Serial.print`, which bypasses stdio |
| | The panic handler's own output (see [backtraces](#backtraces-when-the-project-writes-core-dumps)) |
| | The owner link and QR code bitBang prints, which go to the serial port only |

Once capture works, `bitbang_console_init` logs `capturing into a 65536 byte
ring` (tag `bb_console`) and prints a boot banner into the ring and the serial port:

```
--- boot #44: panic (3 in a row) | app 1.2.0 (a1b2c3d4) ---
```

The banner ends with `| log starts here` when the previous boot's ring wasn't
kept. If `bitbang_console_init` can't open `/dev/console`, it doesn't redirect at
all and returns `ESP_FAIL`.

## The ring buffer

The ring holds bytes, not lines, so a partial line is stored at once. Every
byte has a sequence number, counted from 0 when the ring was last started
fresh; at 64 bits, it never wraps in practice. Two functions give the ring's
current extent in sequence numbers:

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

`bitbang_console_write` appends `len` bytes from `data` to the ring, without
sending them to the serial port. It never blocks, allocates or logs. A write
larger than the ring keeps only its last `CONFIG_BITBANG_CONSOLE_RING_BYTES`
bytes. Before `bitbang_console_init`, it does nothing.

### Reading with a cursor

```c
size_t bitbang_console_read(uint64_t *cursor, void *out, size_t max,
                            uint64_t *dropped);
```

`bitbang_console_read` reads the ring from a cursor of your own: a sequence
number, kept between calls. It copies up to `max` bytes, starting at
`*cursor`, into `out`, advances `*cursor` past them, and returns how many it
copied; 0 means the cursor has caught up with the newest byte. If `*cursor`
points at bytes the ring has already overwritten, `bitbang_console_read`
moves it to `bitbang_console_first()` and writes the number of bytes skipped
into `*dropped` (which may be NULL). A loop that drains the ring:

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

A viewer can read the console two ways: the backlog, all at once, or the
live stream, which keeps going. Both are under `/__bitbang/`, which bitBang
answers before passing anything to your server, so they work with
`cfg.bridge = false` too.

### The backlog: GET /__bitbang/console

`GET /__bitbang/console` (the path is `BITBANG_CONSOLE_PATH`) returns the
ring's contents, oldest first, as `text/plain; charset=utf-8`, and ends. `?tail=N` caps it at N bytes. The
`X-BitBang-Console-Head` header gives the head sequence at the time of the
request.

### The live stream

A viewer opens a WebSocket on the same path, which the browser runtime
carries as a `console` stream. `?tail=N` asks for N bytes of history first, and
`?since=<seq>` resumes from a sequence number, so a reconnect picks up where
it left off. Up to 4 viewers at once; a fifth is refused. A viewer that falls
behind is told how many bytes it lost. The panel speaks this for you.

## Input from viewers

Input means a viewer typing into the console, onto the device's stdin, as
at a serial terminal. It's off until the app calls
`bitbang_console_input_enable`, and nothing else turns it on.

```c
esp_err_t bitbang_console_input_enable(void);
bool bitbang_console_input_enabled(void);   /* whether it has been called */
```

Remote stdin makes every serial command handler a remote capability. A
handler written for someone at the bench, such as a `reset` that factory
resets, then answers anyone with the owner link. Only a viewer whose link
carries `BB_ACCESS_CONSOLE_INPUT` can type; the owner link does, the share
link doesn't. The device logs a warning when input is enabled.

Call `bitbang_console_input_enable` after `bitbang_start` and before anything
reads stdin. Without a running console, it returns `ESP_ERR_INVALID_STATE`.
`bitbang_console_input_enable`:

- creates a 512-byte input queue,
- reopens stdin onto `/dev/bbconsole`, unbuffered,
- feeds the same queue from the local serial port (task `bb_con_in`), so the
  bench and the browser type into the same line. If that task can't start,
  only viewers can type, and a warning says so.

A read of stdin blocks for the first byte, then returns whatever else is
waiting. A non-blocking descriptor returns `EAGAIN` when the queue is empty.
With `CONFIG_BITBANG_SERIAL_SETUP` on, serial lines starting with `bb>` go to
bitBang's setup protocol and never reach stdin.

A viewer's keystrokes are dropped while input is off, and bytes that don't
fit in the queue are lost. The serial console's line
ending translation applies to them too: with
`CONFIG_LIBC_STDIN_LINE_ENDING_CR` a CR becomes LF, and with
`CONFIG_LIBC_STDIN_LINE_ENDING_CRLF` a CR is dropped. Browsers send CR for
Enter.

### Answering the terminal

linenoise in full mode asks the terminal for its size at the start of every
line, and no one terminal can answer for several viewers and a serial
monitor. With input on, the device takes those queries out of the output and
answers them itself, as a terminal 256 columns wide, so full-mode linenoise
works for every viewer.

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

From C, these functions read the saved crash:

```c
bool        bitbang_console_crash(bitbang_console_crash_t *out);
char       *bitbang_console_crash_text(size_t *len);
esp_err_t   bitbang_console_crash_seen(void);
uint32_t    bitbang_console_boot(void);
const char *bitbang_console_reason_name(uint32_t reason);
```

- `bitbang_console_crash` returns true when a crash is saved, and fills
  `*out` with its details (`out` may be NULL).
- `bitbang_console_crash_text` returns the excerpt as a NUL-terminated
  string the caller frees, with its length in `*len`; NULL when none is
  saved.
- `bitbang_console_crash_seen` marks the crash seen, which stops the boot
  warning and the panel's offer, as `POST {"seen":true}` does.
- `bitbang_console_boot` returns this boot's number: 0 with the console off,
  or when NVS wasn't available.
- `bitbang_console_reason_name` names a reset reason (an
  `esp_reset_reason_t`): "panic", "task watchdog", ...

For example, to report a crash nobody has looked at yet:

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

`bitbang_console_crash_t` has `boot` (the boot that crashed), `reason` (an
`esp_reset_reason_t`), `uptime_ms`, `in_a_row`, `seen`, `app` (the crashed
image's version) and `elf` (the first 8 hex digits of its ELF SHA-256).

### Backtraces, when the project writes core dumps

The panic handler prints the reason, registers and backtrace straight to the
UART, so they aren't in the ring. `sdkconfig.bitbang` writes core dumps to
flash (`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`, ELF format), and bitBang's
partition tables have a 128 KB `coredump` partition. With both the setting and
the partition, on an Xtensa chip (the ESP32 and ESP32-S3), the boot after a panic or watchdog reads the dump's summary and appends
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
tab completion) that calls `esp_console_run`.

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
