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
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The path the backlog is served on. Everything under /__bitbang/ belongs to
 * BitBang; ?tail=N caps how many bytes are returned. */
#define BITBANG_CONSOLE_PATH "/__bitbang/console"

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

/* -- the live stream, type `console` on its own SWSP stream -- */

/* Take a stream whose SYN said {"type":"console"}. `syn` is the parsed frame.
 * Returns 0 when the stream is now the console's, non-zero to decline it --
 * which the caller should answer as it would any request it cannot serve. */
int bitbang_console_stream_open(const char *peer_id, void *dc, uint32_t stream,
                                const void *syn);

/* A later frame on a stream the console may own. Returns true when it did,
 * which is how the caller knows not to treat it as an HTTP body. */
bool bitbang_console_stream_frame(const char *peer_id, uint32_t stream,
                                  uint16_t flags);

#ifdef __cplusplus
}
#endif
#endif /* BITBANG_CONSOLE_H */
