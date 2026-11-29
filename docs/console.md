# The device console

The device console keeps the device's recent output and serves it to a browser.
It is a ring of bytes in PSRAM. A viewer that connects late still sees what
was logged before it arrived, including the lines before a crash it came to
investigate. Firmware can also let viewers type into stdin. That turns the
console into a remote serial terminal.

This guide covers the firmware side, the wire side, and the browser side. For
the library as a whole, see [api.md](api.md). For streams in general, see
[streams.md](streams.md). The log level control that appears on the console
toolbar is a setting; see [settings.md](settings.md).

The component is `components/bitbang_console`. Its header is
`bitbang_console.h`.

## Turning it on

The console is on by default. Two switches control it.

- `CONFIG_BITBANG_CONSOLE` (menuconfig: BitBang > Console). Default `y`. Off,
  nothing is captured and no ring is allocated.
- `bitbang_config_t.console`. Default `true` in `BITBANG_CONFIG_DEFAULT()`. Set
  it to `false` to build the console in but not start it.

The ring size is `CONFIG_BITBANG_CONSOLE_RING_BYTES`. The default is 65536. The
range is 4096 to 1048576.

You do not normally call `bitbang_console_init` yourself. `bitbang_start` calls
it when `cfg.console` is true. It does so early, so the backlog starts near the
top of the boot. If init fails, `bitbang_start` returns that error.

```c
bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();   /* console on */
ESP_ERROR_CHECK(bitbang_init(&cfg));
ESP_ERROR_CHECK(bitbang_start(page));   /* the console starts capturing here */
```

`bitbang_console_init` is safe to call twice. The second call does nothing.

### Why the code tests the ring size, not the switch

The source decides whether the console exists by testing
`CONFIG_BITBANG_CONSOLE_RING_BYTES`, not `CONFIG_BITBANG_CONSOLE`. The size
option depends on the switch, so it is defined exactly when the switch is on. A
build configured before the switch existed has the size but not the switch
until it reconfigures. Testing the switch would silently drop the console in
that build. Testing the size keeps it.

When the size is undefined, the ring size is 0. Init then returns `ESP_OK` and
captures nothing. That is a deliberate build, not a failure.

## Required configuration

The ring is allocated with `heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`. It costs
PSRAM heap and no internal RAM. PSRAM must be enabled and added to the heap.

`components/bitbang_signaling/src/config_check.c` fails the build with
`#error` when `CONFIG_SPIRAM` is off. That check is for BitBang as a whole, and
the console relies on it. `sdkconfig.bitbang` sets `CONFIG_SPIRAM=y`. List it
first in your project's `SDKCONFIG_DEFAULTS`, as the examples do:

```cmake
set(SDKCONFIG_DEFAULTS "${BITBANG_SDKCONFIG_DEFAULTS}" "sdkconfig.defaults")
```

Nothing else is enforced for the console. In particular, no noinit or
`SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY` setting is required, because the ring
does not use a noinit section (see below).

If there is no PSRAM for the ring at run time, init logs
`no PSRAM for a N byte ring` and returns `ESP_ERR_NO_MEM`.

## What is captured

Init reopens stdout and stderr onto a VFS device, `/dev/bbconsole`. Every
write to that device goes into the ring and then on to `/dev/console`, the
serial console it was going to before. The serial port sees the same bytes as
before. Every task follows the redirect, including tasks already running.

Captured, after init:

- `ESP_LOGx`, whose default output is `vprintf` to stdout.
- `printf`, `puts`, and anything else written to stdout or stderr.
- Arduino's `log_x`, when `CONFIG_ARDUHAL_ESP_LOG` is on.

Not captured:

- Anything before init.
- `ESP_EARLY_LOGx` and any output from an ISR. Both go to ROM `ets_printf`.
- Output written straight to a serial driver.
- An `esp_log_set_vprintf` function of your own that does not chain to
  `vprintf`.
- Arduino's `Serial.print`. It reaches the UART driver without passing stdio.

stdout stays line buffered and stderr stays unbuffered. The device reports
itself as a character device, so stdio treats it as a terminal.

Init writes one line of its own once capture works:

```
I (...) bb_console: capturing into a 65536 byte ring
```

If init cannot open `/dev/console`, it does not redirect at all. Capturing
output by taking it off the serial port would be worse than not capturing it.

## The ring buffer

The ring is byte oriented, not line oriented. A partial line is stored at once,
with no wait for a newline.

Every byte has a sequence number. The count starts at 0 at init and never
wraps in practice.

- `bitbang_console_head()` returns the total bytes ever written. The next
  byte written gets this number.
- `bitbang_console_first()` returns the oldest sequence still in the ring.
  Anything below it has been overwritten.

The ring lives in the PSRAM heap. It does not survive a reset. A reboot starts
an empty ring at sequence 0. The design doc describes a noinit version that
would survive a reset; that is not what the code does today.

### Writing bytes yourself

```c
void bitbang_console_write(const void *data, size_t len);
```

This appends raw bytes to the ring. It does not send them to the serial port.
It never blocks, never allocates, and never logs. It takes bytes rather than a
format string because it is also the entry point for a tee inside the Arduino
core, so `Serial` output can reach the ring. That tee is a change in the board
package, not in this component.

A write larger than the ring keeps only its last `RING_BYTES` bytes. Before
init, or with the ring size 0, the call does nothing.

### Reading with a cursor

```c
size_t bitbang_console_read(uint64_t *cursor, void *out, size_t max,
                            uint64_t *dropped);
```

The cursor is a sequence number. Each call copies up to `max` bytes from
`*cursor` and advances it. A return of 0 means the cursor is current.

If the cursor points at bytes that were overwritten, the call moves it to
`bitbang_console_first()` and puts the gap in `*dropped`. The reader can then
say how much it lost instead of showing a stream with a silent hole. Pass
`NULL` for `dropped` if you do not care.

A short loop that drains everything new:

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

Do not log from inside such a loop. Each log line lands in the ring you are
reading.

## Serving it to viewers

When init succeeds it advertises the `console` stream type. A build with the
console off, or one that found no PSRAM, does not advertise it. Viewers reach
the ring two ways. Both live under `/__bitbang/`, which BitBang answers before
any request is bridged to your own HTTP server. They work with
`cfg.bridge = false` too.

### The backlog: GET /__bitbang/console

A plain GET returns the history and then ends. The path is
`BITBANG_CONSOLE_PATH`.

- `?tail=N` caps how many bytes come back. Without it you get everything the
  ring holds.
- The body is `text/plain; charset=utf-8`, oldest first.
- The header `X-BitBang-Console-Head` gives the head sequence at the time of
  the request, so a viewer can follow from there.

### The live stream

A viewer opens a WebSocket on the same path:

```js
new WebSocket('/__bitbang/console?tail=65536')
```

The browser runtime turns this into a stream whose SYN is
`{"type":"console","tail":65536}`. The device hands any SYN of type `console`
to `bitbang_console_stream_open`. You do not call that function or
`bitbang_console_stream_frame` yourself; `bitbang_httpd` does.

The SYN picks where the viewer starts:

- `since`: resume from this sequence. A value older than the ring is clamped,
  and the gap is reported.
- `tail`: how many bytes of history a fresh viewer wants. It is capped at what
  the ring holds.
- Neither: everything the ring holds.

The device answers the SYN with a JSON reply:

```json
{"first_seq":0,"head":5120,"from":0,"input":false}
```

- `first_seq`: the oldest byte in the ring when the stream opened.
- `head`: the head at open. Bytes past it are live.
- `from`: the sequence the viewer starts at.
- `input`: whether the firmware lets viewers type.

No data goes out before this reply. After it, every DAT frame is one tag byte
and then bytes:

| Tag    | Meaning                                  |
|--------|------------------------------------------|
| `0x00` | history, from before the stream opened   |
| `0x01` | live output                              |
| `0x02` | JSON control, such as `{"dropped":4096}` |

A chunk that crosses from history into live is tagged live. A `dropped`
control means the viewer fell behind the ring and lost that many bytes.

How the device sends:

- A pump task, `bb_console`, polls every 100 ms. It does not signal from the
  writer, so `ESP_LOGx` stays cheap.
- Each pass sends at most 8 chunks of 1024 bytes per viewer. One viewer
  catching up cannot starve the others.
- Up to 4 viewers at once. A fifth stream is refused with a warning.
- A send failure starts a backoff. The pump leaves that viewer alone for 1 s
  while the output waits in the ring. After 2 s with no new failure the run is
  over. After 5 s of failures the device closes the stream with a FIN, so a
  browser still there reconnects and resumes.
- When a peer's session ends, its viewers are dropped at once.

## Input from viewers

Input is off until the firmware turns it on. Nothing else turns it on.

```c
esp_err_t bitbang_console_input_enable(void);
bool bitbang_console_input_enabled(void);
```

Think before you call it. Remote stdin turns every serial command handler in
the firmware into a remote capability. Anyone with the device's access code
can type; there are no view-only links yet. A handler written for someone at
the bench, such as `reset` doing a factory reset, now answers anyone with the
URL. The device logs a warning saying so when input is enabled.

Call it after the console is up (that is, after `bitbang_start`) and before
anything reads stdin. Before init it returns `ESP_ERR_INVALID_STATE`.

What it does:

- Creates one input queue of 512 bytes.
- Reopens stdin onto `/dev/bbconsole`, unbuffered.
- Starts a task, `bb_con_in`, that reads the local serial console through
  `/dev/console` and feeds the same queue. The bench and the browser can both
  type, into the same line. If that task cannot start, only viewers can type,
  and a warning says so.

A read of stdin blocks for the first byte, then returns whatever else is
already waiting. A non-blocking descriptor returns `EAGAIN` when empty.

### How typed bytes arrive

A viewer sends DAT frames on its console stream. A frame whose first byte is
`0x00` carries stdin bytes, the same framing as a shell stream. The device
passes the rest to `bitbang_console_input_push`. With input off, the frame is
still claimed by the console and dropped.

`bitbang_console_input_push` never blocks. If the queue is full, bytes are
lost. It applies the same line ending translation the serial console applies:
with `CONFIG_LIBC_STDIN_LINE_ENDING_CR`, CR becomes LF; with
`CONFIG_LIBC_STDIN_LINE_ENDING_CRLF`, CR is dropped. A browser sends CR for
Enter.

Viewers learn whether to offer a cursor from `"input"` in the SYN reply.

### Answering the terminal

linenoise in full mode measures the terminal at the start of every line. It
writes `ESC[6n` (where is the cursor), `ESC[999C` (move far right), `ESC[6n`
again, and `ESC[nD` (move back). It blocks on stdin for each answer.

The console has many viewers and a serial monitor, so no single terminal can
answer. Once input is enabled, `dev_write` intercepts these sequences:

- `ESC[999C` starts the width probe and is removed from the output.
- `ESC[6n` is answered by the device itself. It pushes `ESC[1;256R` during the
  probe and `ESC[1;1R` otherwise, at the front of the input queue, so a key
  typed a moment ago is not read as the answer.
- `ESC[nD` during the probe ends it and is removed.

None of these reach the ring or the serial port, so no terminal ever sees the
question. The reported width is a constant 256 columns. All other escape
sequences pass through unchanged. Before input is enabled, nothing is
intercepted.

## The crash after a reset

The ring is in PSRAM that ESP-IDF leaves uninitialized
(`EXT_RAM_NOINIT_ATTR`), so it survives a reset that keeps the chip powered. On
the boot after a panic, a watchdog, or a CPU lockup, the console adopts the
ring, so the crashed boot's last output is still in the backlog, and copies
its last `BITBANG_CONSOLE_CRASH_BYTES` (8 KB by default) to NVS, where it
outlives a power cycle too. The design is in device-console.md (bitbang-docs),
"Keeping the crash across a power cycle".

- **One slot.** A new crash replaces the saved one. A crash loop keeps the
  latest, with how many abnormal resets came in a row.
- **Written only after an abnormal reset**, never on an ordinary boot, so an
  uneventful boot cannot overwrite the crash.
- **A boot counter** in NVS (namespace `bb_crash`) numbers every boot, so a
  crash reads as "boot #41, 3 boots ago". With the console off, nothing is
  written.
- **Every boot prints a banner** into the log: `--- boot #N: reason | app
  version (elf) ---`.
- **On the serial port**, the boot after the crash prints the whole excerpt
  once, between `--- crash in boot #N ... ---` and `--- end of crash ---`, and
  later boots print one warning while nobody has looked at it.
- **Needs** `CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY`, which
  `sdkconfig.bitbang` sets; the build stops with an error without it.
  `BITBANG_CONSOLE_CRASH_BYTES` is a copy of the ring's tail, so it cannot be
  larger than `BITBANG_CONSOLE_RING_BYTES`.

### Backtraces, when the project writes core dumps

The panic handler prints the reason, registers and backtrace straight to the
serial port, so they are not in the ring. If the project writes core dumps to
flash (`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH` with the ELF format, and a
`coredump` partition), the boot after a crash reads the dump's summary and adds
it to the end of the crashed boot's output, before the excerpt is saved:

```
--- core dump: abort() was called at PC 0x4200eac9 on core 1 | task repl | PC 0x403805d1 ---
EXCCAUSE 0x00000000 (IllegalInstruction)  EXCVADDR 0x00000000
A0  0x...  A1  0x...  A2  0x...  A3  0x...
...
EPC1 0x...
Backtrace: 0x403805d1 0x4038059d 0x403877a2 0x4200eac9 0x4204146b 0x4200ea3d 0x40381035
```

The registers are the crashed task's, as the panic handler's own dump shows
them. EXCCAUSE names an exception only when there was one: after an `abort()`
or a failed assert it is whatever the register held, and the reason text on
the first line is what happened.

`idf.py monitor` turns the addresses into function names as it prints them;
elsewhere, decode them with `xtensa-esp32s3-elf-addr2line -pfiaC -e
build/<app>.elf` against the crashed image (the excerpt's banner names its ELF
SHA). Without core dumps nothing changes.

- Only a panic or a watchdog through the panic handler looks for a dump.
- A dump already attached to an earlier crash, or from another image, is not
  attached; the line says so instead. The dump stays in flash for
  `idf.py coredump-info`.
- `examples/repl/partitions-coredump.csv` is the REPL's table with a
  128 KB `coredump` partition added, to try it with.

Over HTTP, `GET /__bitbang/console/crash` returns the saved crash as JSON, or
404 when there is none:

```json
{"boot": 41, "this_boot": 44, "reason": "panic", "uptime_ms": 734120,
 "in_a_row": 1, "seen": false, "app": "1.2.0", "elf": "a1b2c3d4",
 "text": "..."}
```

`POST` `{"seen":true}` marks it seen: the panel stops offering it and the
serial warning stops. The text stays until the next crash replaces it. The
console's SYN reply carries `"boot"` and a `"crash"` summary (no text), so a
viewer learns of a crash without asking.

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

`bitbang_console_boot()` is this boot's number and
`bitbang_console_reason_name()` names an `esp_reset_reason_t`.

## Walkthrough: examples/repl

The REPL example is an `esp_console` command line you can reach from the
bench and from a browser at once. Almost all of it is stock ESP-IDF. The
BitBang part is underneath stdin and stdout.

### The startup order

```c
bitbang_config_t cfg = BITBANG_CONFIG_DEFAULT();   /* console on */
cfg.on_state = on_state;
ESP_ERROR_CHECK(bitbang_init(&cfg));
httpd_handle_t page = page_server_start();

bitbang_settings_log_pin("bitbang_signaling_if", ESP_LOG_WARN);
bitbang_settings_log_pin("bitbang_httpd", ESP_LOG_WARN);
bitbang_settings_log_pin("bb_direct", ESP_LOG_WARN);
bitbang_settings_log_pin("sctp", ESP_LOG_WARN);            /* every 10 s */
bitbang_settings_log_pin("bitbang_verify", ESP_LOG_WARN);  /* while busy */

ESP_ERROR_CHECK(bitbang_start(page));   /* the console starts capturing here */
ESP_ERROR_CHECK(bitbang_console_input_enable());

esp_console_config_t console_cfg = ESP_CONSOLE_CONFIG_DEFAULT();
ESP_ERROR_CHECK(esp_console_init(&console_cfg));
register_commands();
xTaskCreate(repl_task, "repl", 4096, NULL, tskIDLE_PRIORITY + 2, NULL);
```

### Keeping it quiet

Log lines print into the line being typed. The example keeps them out two
ways.

- Log pins. Every received frame logs at INFO, which is a line per keystroke,
  and the transport reports its health on a timer. `bitbang_settings_log_pin`
  holds each noisy tag at WARN. A pin stays in force when someone raises the
  log level later. See [settings.md](settings.md).
- A quiet build default. `sdkconfig.defaults` sets
  `CONFIG_LOG_DEFAULT_LEVEL_ERROR=y` and `CONFIG_LOG_MAXIMUM_LEVEL_INFO=y`. The
  `log info` command raises the level at run time. It is a build default, not
  a setting written at startup, because a written setting is saved to flash and
  would carry over to the next firmware flashed on the board.

It also turns off `CONFIG_BITBANG_URL_QR`, so the QR code is not the first
thing in the backlog.

### The loop

The example runs its own linenoise loop. It does not use
`esp_console_new_repl_usb_serial_jtag`. That constructor probes the terminal
and waits briefly for an answer. With input merged, the bench terminal often
answers late, and the reply lands in the queue as typing. It also installs a
serial driver the example does not need.

```c
linenoiseSetMultiLine(0);
linenoiseHistorySetMaxLen(HISTORY_LINES);
linenoiseSetCompletionCallback(&esp_console_get_completion);
linenoiseSetHintsCallback((linenoiseHintsCallback *) &esp_console_get_hint);
for (;;) {
    char *line = linenoise(PROMPT);
    ...
    esp_console_run(line, &ret);
    linenoiseFree(line);
}
```

linenoise runs in full mode: history on the arrows, editing within the line,
and tab completion. Its width probe is answered by the console, as described
above.

### Commands

`help`, `free`, `uptime`, `version`, `log`, `url`, `echo`, `restart`, `crash`.
Add your own with `esp_console_cmd_register`.

`crash` prints the saved crash, and `crash seen` dismisses it. To test crash
saving, turn on `BITBANG_REPL_TEST_COMMANDS` (BitBang REPL menu), which adds
`panic`: it calls `abort()`. Never ship a build with it on, because anyone
with the device's URL could crash the device.

`log` reads and writes the `console.log_level` setting rather than calling
`esp_log_level_set`, so pinned tags stay pinned.

`url` prints the device's URL, with its access code:

```c
printf("https://%s/%s#%s\n", CONFIG_BITBANG_SERVER, bitbang_uid(),
       bitbang_access_code());
```

The library also prints the URL in a box when the device registers.

### The page

The example serves one page at `/`. It is the console, full window:

```html
<div id=con data-bitbang-page=console data-bitbang-keys=page data-bitbang-toolbar=none></div>
<script src=/__bitbang__/bitbang.js></script>
```

Opening the device's URL opens the REPL, and you can type straight away.

## The browser side

### Embedding the panel in your page

Put an element on your page and include `bitbang.js`:

```html
<div data-bitbang-page="console"></div>
<script src="/__bitbang__/bitbang.js"></script>
```

`bitbang.js` sees the element and loads `console-panel.js`, which mounts into
a shadow root on it. Attributes on the element:

- `data-bitbang-collapsible`: adds a toggle that folds the console down to the
  toggle. Folded, the panel closes its stream; unfolding resumes from where it
  read to.
- `data-bitbang-drawer`: instead, a drawer up from the bottom of the window,
  18rem tall, closed until a `<button data-bitbang-open="console">` opens it
  (left empty, it gets a terminal icon; a page without one gets one in the
  bottom right corner). A pin and Close in its toolbar; the pin docks it at
  the bottom of the page, remembered per page in the browser. On a phone it
  is the full height. Closed, it closes its stream, as folded.
- `data-bitbang-keys="page"`: keys typed anywhere on the page go to the
  device, except keys aimed at a field, button, or link. Without it, click the
  log, then type.
- `data-bitbang-toolbar="none"`: no toolbar. The connection state shows in a
  corner only while it is not "connected".

Embedded, the log is 18rem tall by default. A height you set on the element
wins. The panel's CSS custom properties, such as `--accent`, `--dim`,
`--line`, `--bad`, and `--ok`, cross the shadow boundary and are the way to
style it. The REPL page sets them on its element.

### The standalone page

Every device also has a console page that needs no firmware HTML:

```
https://<server>/<uid>#<code>/*console
```

It is a meta-page. The server provides the page and the device provides only
the data.

### What the panel does

- Opens `/__bitbang/console?tail=65536` the first time, and
  `?since=<seq>` on each reconnect, so a reconnect resumes instead of
  replaying.
- Reconnects with backoff, from 1 s up to 15 s.
- Shows `[N bytes older than the buffer are gone]` when `first_seq` is past
  `from`, and `[N bytes dropped -- viewer fell behind]` on a `dropped`
  control.
- Renders history and live the same way.
- Colors lines by the IDF level letter (`E`, `W`, `I`, `D`, `V`), matching
  `idf.py monitor`. ANSI color escapes, when present, win. You do not need
  `CONFIG_LOG_COLORS`.
- Handles the line editing escapes linenoise uses on the current line: erase
  in line, cursor left and right, set column, and clear screen. It ignores
  sequences that move between lines.
- Offers a cursor only when the SYN reply says `"input": true`. Keys and pastes
  go out as `0x00` frames of at most 1024 bytes. Enter is sent as CR,
  Backspace as Ctrl-H, and the arrows, Home, End, and Delete as their escape
  sequences.
- Shows a strip under the toolbar when the SYN reply reports a crash nobody
  has dismissed: "Crash in boot #41, 3 boots ago: panic after 12.2 min".
  Show opens the excerpt, Download saves it as a text file, Dismiss marks it
  seen on the device. Both render the REPL's line editing as a terminal
  would, so a typed command reads as one line rather than one redraw per key;
  the endpoint keeps the raw bytes. The excerpt is ordinary selectable text in every mode
  (standalone, embedded, `keys="page"`, no toolbar), and Ctrl-C with text
  selected copies rather than interrupting the device. Open, the excerpt and
  the log share the panel's height. Folded, the strip hides with the rest of
  the panel and returns on unfolding.
- Shows settings declared for the console panel, such as the log level, in its
  toolbar. See [settings.md](settings.md).
