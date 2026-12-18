/*
 * The device console: a ring of recent log output, readable over BitBang.
 *
 * The point is the backlog. A serial monitor shows you nothing that happened
 * before you opened it, which is why everyone has rebooted a board to see the
 * message they missed. This keeps the last N bytes, so connecting late still
 * shows the crash.
 *
 * What is captured is everything written to stdout or stderr after
 * bitbang_console_init: ESP_LOGx (whose default output is vprintf to stdout),
 * printf, puts, and Arduino's log_x when CONFIG_ARDUHAL_ESP_LOG is on. Init
 * reopens both streams onto a VFS device that keeps a copy and passes
 * everything on to the serial console unchanged.
 *
 * Not captured: anything before init, ESP_EARLY_LOGx and anything from an ISR
 * (both go to ROM's ets_printf), output written straight to a serial driver,
 * an application's own esp_log_set_vprintf function that does not chain to
 * vprintf, and Arduino's Serial.print, which reaches the UART driver without
 * passing stdio. Serial needs a tee inside the core, which is a change in the
 * board package rather than here; see device-console.md.
 *
 * Reading is cursor-based so a viewer can resume rather than re-read, and a
 * reader that falls behind is told how many bytes it lost rather than being
 * handed a silently truncated stream.
 */
#ifndef BITBANG_CONSOLE_H
#define BITBANG_CONSOLE_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The path the backlog is served on. Everything under /__bitbang/ belongs to
 * BitBang; ?tail=N caps how many bytes are returned. */
#define BITBANG_CONSOLE_PATH "/__bitbang/console"

/* The saved crash: GET for it, POST {"seen":true} once someone has looked. */
#define BITBANG_CONSOLE_CRASH_PATH "/__bitbang/console/crash"

/* Allocate the ring and start capturing. Safe to call twice; the second call
 * does nothing. Returns ESP_OK even when the ring size is 0 -- that is a
 * deliberate build rather than a failure, and capture simply does nothing. */
esp_err_t bitbang_console_init(void);

/* Append bytes. Never blocks, never allocates, and never logs -- logging from
 * here would recurse through the capture hook that calls it.
 *
 * Also the entry point for the Arduino core's Serial tee, which is why it
 * takes bytes rather than a format string. */
void bitbang_console_write(const void *data, size_t len);

/* Total bytes ever written. Monotonic, and the sequence number a cursor is
 * expressed in: "what did I miss" is a subtraction. */
uint64_t bitbang_console_head(void);

/* The oldest sequence still in the ring. Anything below it has been
 * overwritten. */
uint64_t bitbang_console_first(void);

/* Copy out from *cursor, advancing it by what was copied.
 *
 * A cursor pointing at bytes that have since been overwritten is moved forward
 * to the oldest surviving byte and the gap is reported in *dropped, so a
 * viewer can say "4096 bytes lost" instead of quietly showing a stream with a
 * hole in it. Pass dropped as NULL if you do not care.
 *
 * Returns the number of bytes written to out; 0 means the cursor is current. */
size_t bitbang_console_read(uint64_t *cursor, void *out, size_t max,
                            uint64_t *dropped);

/* Internal: where a reader starts to get the last `tail` bytes, or everything
 * the ring holds when that is less; UINT64_MAX asks for everything. *head and
 * *first, when not NULL, are bitbang_console_head and _first at the same
 * moment. */
uint64_t bitbang_console_tail_cursor(uint64_t tail, uint64_t *head,
                                     uint64_t *first);

/* -- the live stream, type `console` on its own SWSP stream. Internal: called
 * by bitbang_httpd. A sketch does not call these. -- */

/* Take a stream whose SYN said {"type":"console"}. `syn` is the parsed frame.
 * Returns 0 when the stream is now the console's, non-zero to decline it --
 * which the caller should answer as it would any request it cannot serve. */
int bitbang_console_stream_open(const char *peer_id, void *dc, uint32_t stream,
                                const void *syn);

/* Internal: a later frame on a stream the console may own. Returns true when
 * it did, which is how the caller knows not to treat it as an HTTP body. A DAT
 * frame is a viewer's input, framed as shell input is (swsp.md 5.4 and 5.6). */
bool bitbang_console_stream_frame(const char *peer_id, uint32_t stream,
                                  uint16_t flags, const uint8_t *payload,
                                  size_t len);

/* -- input: what a viewer types, onto the device's stdin -- */

/* Let viewers type. Off until called, and nothing else turns it on.
 *
 * Remote stdin turns every serial command handler the firmware has into a
 * remote capability, and a lot of firmware assumes whoever reaches the serial
 * port is standing next to the board -- type `reset` and it factory-resets. Only
 * the firmware knows whether its handlers were written for that, so only the
 * firmware can agree. Once it has, a viewer whose link carries
 * BB_ACCESS_CONSOLE_INPUT can type; one that can only read the console cannot.
 *
 * Reopens stdin onto the console device, which then serves one input queue fed
 * by viewers and by the local serial console, so the bench and the browser can
 * both type, as two people on one serial line would. Viewers learn it from
 * "input": true in the console stream's opening reply.
 *
 * Call after bitbang_console_init and before anything reads stdin -- an
 * esp_console REPL, say, which then needs no knowledge of BitBang. */
esp_err_t bitbang_console_input_enable(void);

bool bitbang_console_input_enabled(void);

/* Internal: for the serial setup (bitbang's bb_serial.c).
 *
 * Lines typed at the local serial port that start with `prefix` go to `fn`,
 * with the prefix taken off, and never reach stdin -- so a REPL on the same
 * port doesn't see them. Everything else passes through as before. One tap;
 * a second is ESP_ERR_INVALID_STATE.
 *
 * Starts the port's one reader, which input_enable shares, and needs nothing
 * else: callable before bitbang_console_init. `fn` runs on that reader, so
 * typing waits while it does. A line over 511 bytes is dropped. */
esp_err_t bitbang_console_serial_tap(const char *prefix,
                                     void (*fn)(char *line, void *user), void *user);

/* Internal: for what only the serial port may see -- the owner link, and the
 * setup protocol that carries it to the installer.
 *
 * Written to the serial port and never into the ring, so a viewer reading the
 * console remotely never sees it (device-access.md, *Printing the URLs*). The
 * serial port is privileged already: whoever is on it can reflash the board.
 * Before capture starts, or with it off, stdout is the serial port, and this
 * writes there. */
void bitbang_console_serial_only(const char *text, size_t len);

/* Internal: called by the console stream.
 *
 * Bytes a viewer typed, for the console stream to hand over. Never blocks: it
 * is called on the thread that receives every packet, and a full queue loses
 * bytes rather than holding that thread up. */
void bitbang_console_input_push(const void *data, size_t len);

/* -- boots and the saved crash (device-console.md, "Keeping the crash across
 * a power cycle") -- */

/* This boot's number: a counter in NVS, one more on every boot. 0 when the
 * console is off or NVS was unavailable. */
uint32_t bitbang_console_boot(void);

/* The last crash, saved to NVS on the boot that followed it. */
typedef struct {
    uint32_t boot;          /* the boot that crashed */
    uint32_t reason;        /* esp_reset_reason_t of the reset after it */
    uint32_t uptime_ms;     /* how long that boot had run; 0 if unknown */
    uint32_t in_a_row;      /* abnormal resets in a row, this one included */
    bool     seen;          /* someone has viewed or dismissed it */
    char     app[32];       /* the crashed image's version */
    char     elf[9];        /* and the start of its ELF SHA-256 */
} bitbang_console_crash_t;

/* True, filling *out if it is not NULL, when a crash is saved. */
bool bitbang_console_crash(bitbang_console_crash_t *out);

/* The saved crash's text: the last BITBANG_CONSOLE_CRASH_BYTES of the crashed
 * boot's output, NUL-terminated, which the caller frees. NULL when none. */
char *bitbang_console_crash_text(size_t *len);

/* Someone has looked: the boot-time notice stops. */
esp_err_t bitbang_console_crash_seen(void);

/* "panic", "task watchdog", "power-on": for an esp_reset_reason_t. */
const char *bitbang_console_reason_name(uint32_t reason);

/* Internal: the saved crash as JSON, which the caller deletes: boot, reason,
 * uptime_ms, in_a_row and seen, as the console stream's opening reply carries
 * it; with `full`, also this_boot, app, elf and the excerpt as text, as GET
 * BITBANG_CONSOLE_CRASH_PATH answers. NULL when none is saved or there is no
 * memory. */
cJSON *bitbang_console_crash_json(bool full);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_CONSOLE_H */
